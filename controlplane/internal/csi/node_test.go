package csi

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"korslab/controlplane/internal/keys"
)

type fakeExec struct {
	calls   [][]string
	outputs map[string]string
	errs    map[string]error
}

func (f *fakeExec) Run(ctx context.Context, name string, args ...string) ([]byte, error) {
	call := append([]string{name}, args...)
	f.calls = append(f.calls, call)
	key := strings.Join(call, " ")
	for k, out := range f.outputs {
		if strings.Contains(key, k) {
			return []byte(out), f.errs[k]
		}
	}
	for k, err := range f.errs {
		if strings.Contains(key, k) {
			return nil, err
		}
	}
	return nil, nil
}

func (f *fakeExec) has(substr string) bool {
	for _, c := range f.calls {
		if strings.Contains(strings.Join(c, " "), substr) {
			return true
		}
	}
	return false
}

func (f *fakeExec) count(substr string) int {
	n := 0
	for _, c := range f.calls {
		if strings.Contains(strings.Join(c, " "), substr) {
			n++
		}
	}
	return n
}

func (f *fakeExec) last(substr string) []string {
	for i := len(f.calls) - 1; i >= 0; i-- {
		if strings.Contains(strings.Join(f.calls[i], " "), substr) {
			return f.calls[i]
		}
	}
	return nil
}

type fakeMounter struct {
	mounted map[string]string
	mounts  []string
}

func newFakeMounter() *fakeMounter { return &fakeMounter{mounted: map[string]string{}} }

func (m *fakeMounter) Mount(ctx context.Context, source, target, fsType string, flags []string) error {
	m.mounts = append(m.mounts, fmt.Sprintf("mount:%s:%s:%s:%v", source, target, fsType, flags))
	m.mounted[target] = source
	return nil
}

func (m *fakeMounter) Bind(ctx context.Context, source, target string, readonly bool) error {
	m.mounts = append(m.mounts, fmt.Sprintf("bind:%s:%s:%v", source, target, readonly))
	m.mounted[target] = source
	return nil
}

func (m *fakeMounter) Unmount(ctx context.Context, target string) error {
	m.mounts = append(m.mounts, "umount:"+target)
	delete(m.mounted, target)
	return nil
}

func (m *fakeMounter) IsMounted(ctx context.Context, target string) (bool, error) {
	_, ok := m.mounted[target]
	return ok, nil
}

func setupNode(t *testing.T, fe *fakeExec, fm *fakeMounter, subnqn string) (*Node, string, string) {
	t.Helper()
	root := t.TempDir()
	sys := filepath.Join(root, "sys")
	dev := filepath.Join(root, "dev")
	dir := filepath.Join(sys, "block", "nvme0n1", "device")
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "subsysnqn"), []byte(subnqn+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(dev, 0o755); err != nil {
		t.Fatal(err)
	}
	n := &Node{NodeID: "node-1", StateDir: filepath.Join(root, "state"), Exec: fe, Mounter: fm,
		SysfsRoot: sys, DevRoot: dev, Timeout: 0, Poll: 0}
	return n, root, filepath.Join(dev, "nvme0n1")
}

func stageReq(volumeID, staging, subnqn string, mount *csi.VolumeCapability_MountVolume) *csi.NodeStageVolumeRequest {
	vc := &csi.VolumeCapability{AccessType: &csi.VolumeCapability_Mount{Mount: mount},
		AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER}}
	return &csi.NodeStageVolumeRequest{
		VolumeId: volumeID, StagingTargetPath: staging,
		PublishContext: map[string]string{"traddr": "10.0.0.1", "trsvcid": "4420", "subnqn": subnqn,
			"hostnqn": HostNQN("node-1")},
		VolumeCapability: vc,
	}
}

func TestNodeFilesystemLifecycle(t *testing.T) {
	ctx := context.Background()
	subnqn := "nqn.2026-12.io.korslab:vol-pvc1"
	fe := &fakeExec{}
	fm := newFakeMounter()
	n, root, device := setupNode(t, fe, fm, subnqn)
	staging := filepath.Join(root, "stage")
	target := filepath.Join(root, "target")

	if _, err := n.NodeStageVolume(ctx, stageReq("vol-1", staging, subnqn, &csi.VolumeCapability_MountVolume{FsType: "ext4"})); err != nil {
		t.Fatal(err)
	}
	if args := fe.last("nvme connect"); args == nil || !strings.Contains(strings.Join(args, " "), "-q "+HostNQN("node-1")) ||
		!strings.Contains(strings.Join(args, " "), "-n "+subnqn) {
		t.Fatalf("nvme connect args: %v", args)
	}
	if !fe.has("mkfs.ext4") {
		t.Fatalf("new empty device was not formatted: %v", fe.calls)
	}
	if fm.mounted[staging] != device {
		t.Fatalf("staging mount %q: want device %s (mounts %v)", fm.mounted[staging], device, fm.mounts)
	}
	// Idempotent stage does not connect/format again.
	before := len(fe.calls)
	if _, err := n.NodeStageVolume(ctx, stageReq("vol-1", staging, subnqn, &csi.VolumeCapability_MountVolume{FsType: "ext4"})); err != nil {
		t.Fatal(err)
	}
	if len(fe.calls) != before {
		t.Fatalf("repeat NodeStage ran commands: %v", fe.calls[before:])
	}

	if _, err := n.NodePublishVolume(ctx, &csi.NodePublishVolumeRequest{
		VolumeId: "vol-1", StagingTargetPath: staging, TargetPath: target,
		VolumeCapability: &csi.VolumeCapability{
			AccessType: &csi.VolumeCapability_Mount{Mount: &csi.VolumeCapability_MountVolume{FsType: "ext4"}},
			AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER},
		},
	}); err != nil {
		t.Fatal(err)
	}
	if fm.mounted[target] != staging {
		t.Fatalf("publish bind source %q: want staging %s", fm.mounted[target], staging)
	}

	if _, err := n.NodeExpandVolume(ctx, &csi.NodeExpandVolumeRequest{VolumeId: "vol-1", VolumePath: target}); err != nil {
		t.Fatal(err)
	}
	if !fe.has("nvme ns-rescan") || !fe.has("resize2fs "+device) {
		t.Fatalf("expand commands: %v", fe.calls)
	}

	if _, err := n.NodeUnpublishVolume(ctx, &csi.NodeUnpublishVolumeRequest{VolumeId: "vol-1", TargetPath: target}); err != nil {
		t.Fatal(err)
	}
	if _, still := fm.mounted[target]; still {
		t.Fatal("target still mounted after unpublish")
	}
	if _, err := n.NodeUnstageVolume(ctx, &csi.NodeUnstageVolumeRequest{VolumeId: "vol-1", StagingTargetPath: staging}); err != nil {
		t.Fatal(err)
	}
	if _, still := fm.mounted[staging]; still {
		t.Fatal("staging still mounted after unstage")
	}
	if !fe.has("nvme disconnect -n " + subnqn) {
		t.Fatalf("unstage did not disconnect: %v", fe.calls)
	}
	if _, err := os.Stat(n.statePath("vol-1")); !os.IsNotExist(err) {
		t.Fatalf("state file left after unstage: %v", err)
	}
}

func TestNodeStageKeepsExistingFilesystem(t *testing.T) {
	ctx := context.Background()
	subnqn := "nqn.2026-12.io.korslab:vol-pvc2"
	fe := &fakeExec{outputs: map[string]string{"blkid": "ext4\n"}}
	n, root, _ := setupNode(t, fe, newFakeMounter(), subnqn)
	if _, err := n.NodeStageVolume(ctx, stageReq("vol-2", filepath.Join(root, "stage"), subnqn,
		&csi.VolumeCapability_MountVolume{FsType: "ext4"})); err != nil {
		t.Fatal(err)
	}
	if fe.has("mkfs") {
		t.Fatalf("existing filesystem was reformatted: %v", fe.calls)
	}

	// A different filesystem type must not be reformatted either.
	fe2 := &fakeExec{outputs: map[string]string{"blkid": "xfs\n"}}
	n2, root2, _ := setupNode(t, fe2, newFakeMounter(), subnqn)
	_, err := n2.NodeStageVolume(ctx, stageReq("vol-2", filepath.Join(root2, "stage"), subnqn,
		&csi.VolumeCapability_MountVolume{FsType: "ext4"}))
	if status.Code(err) != codes.FailedPrecondition {
		t.Fatalf("formatting over xfs: %v (want FailedPrecondition)", err)
	}
	if fe2.has("mkfs") {
		t.Fatalf("mismatched filesystem was reformatted: %v", fe2.calls)
	}
}

func TestNodeBlockVolumeAndXFSExpand(t *testing.T) {
	ctx := context.Background()
	subnqn := "nqn.2026-12.io.korslab:vol-pvc3"
	fe := &fakeExec{}
	fm := newFakeMounter()
	n, root, device := setupNode(t, fe, fm, subnqn)
	staging := filepath.Join(root, "stage")
	target := filepath.Join(root, "target-block")

	blockVC := &csi.VolumeCapability{AccessType: &csi.VolumeCapability_Block{Block: &csi.VolumeCapability_BlockVolume{}},
		AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER}}
	_, err := n.NodeStageVolume(ctx, &csi.NodeStageVolumeRequest{VolumeId: "vol-3", StagingTargetPath: staging,
		PublishContext:   map[string]string{"traddr": "10.0.0.1", "trsvcid": "4420", "subnqn": subnqn},
		VolumeCapability: blockVC})
	if err != nil {
		t.Fatal(err)
	}
	if fe.has("mkfs") || fe.has("mount -t") {
		t.Fatalf("block stage formatted or mounted: %v", fe.calls)
	}
	if _, err := n.NodePublishVolume(ctx, &csi.NodePublishVolumeRequest{VolumeId: "vol-3",
		StagingTargetPath: staging, TargetPath: target, VolumeCapability: blockVC}); err != nil {
		t.Fatal(err)
	}
	if fm.mounted[target] != device {
		t.Fatalf("block bind source %q want %s", fm.mounted[target], device)
	}
	if fi, err := os.Stat(target); err != nil || fi.IsDir() {
		t.Fatalf("block target file: %v, %v", fi, err)
	}
	if _, err := n.NodeUnpublishVolume(ctx, &csi.NodeUnpublishVolumeRequest{VolumeId: "vol-3", TargetPath: target}); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(target); !os.IsNotExist(err) {
		t.Fatalf("block target file left: %v", err)
	}

	// XFS online expansion uses the mounted target, not resize2fs.
	fe2 := &fakeExec{}
	n2, root2, _ := setupNode(t, fe2, newFakeMounter(), subnqn)
	stage2 := filepath.Join(root2, "stage")
	if _, err := n2.NodeStageVolume(ctx, stageReq("vol-4", stage2, subnqn,
		&csi.VolumeCapability_MountVolume{FsType: "xfs"})); err != nil {
		t.Fatal(err)
	}
	if _, err := n2.NodeExpandVolume(ctx, &csi.NodeExpandVolumeRequest{VolumeId: "vol-4", VolumePath: root2}); err != nil {
		t.Fatal(err)
	}
	if !fe2.has("xfs_growfs "+root2) || fe2.has("resize2fs") {
		t.Fatalf("xfs expand commands: %v", fe2.calls)
	}
}

type fakeKeyring struct{ keys map[string]int }

func (f *fakeKeyring) AddPSK(identity string, key []byte) error {
	f.keys[identity] = len(key)
	return nil
}

func TestNodeStageTLS(t *testing.T) {
	ctx := context.Background()
	subnqn := "nqn.2026-12.io.korslab:vol-tls"
	fe := &fakeExec{}
	n, root, _ := setupNode(t, fe, newFakeMounter(), subnqn)
	req := stageReq("vol-1", filepath.Join(root, "stage"), subnqn, &csi.VolumeCapability_MountVolume{FsType: "ext4"})
	req.PublishContext[pcTLS] = "true"

	// Without a key the node must refuse, not connect in clear.
	if _, err := n.NodeStageVolume(ctx, req); status.Code(err) != codes.FailedPrecondition || fe.has("nvme connect") {
		t.Fatalf("stage without a key: %v, calls %v", err, fe.calls)
	}
	secret := filepath.Join(root, "secret")
	if err := os.WriteFile(secret, []byte(strings.Repeat("7", 64)), 0o600); err != nil {
		t.Fatal(err)
	}
	s, err := keys.LoadTLSSecret(secret)
	if err != nil {
		t.Fatal(err)
	}
	kr := &fakeKeyring{keys: map[string]int{}}
	n.Keyring = kr
	if n.TLSPSK, err = s.HostPSK(HostNQN("node-1")); err != nil {
		t.Fatal(err)
	}
	if _, err := n.NodeStageVolume(ctx, req); err != nil {
		t.Fatal(err)
	}
	if kr.keys["NVMe0R01 "+HostNQN("node-1")+" "+subnqn] != 32 {
		t.Fatalf("kernel keys: %v", kr.keys)
	}
	if args := fe.last("nvme connect"); args[len(args)-1] != "--tls" || strings.Contains(strings.Join(args, " "), "NVMeTLSkey") {
		t.Fatalf("nvme connect: %v", args)
	}
}

// Native multipath: the per-path entry has no device node, and the disk's number is not the
// controller's.
func TestFindDeviceMultipath(t *testing.T) {
	const nqn = "nqn.2026-12.io.korslab:vol-v1"
	n, root, _ := setupNode(t, &fakeExec{}, &fakeMounter{}, "nqn.other:disk")
	add := func(name string) {
		dir := filepath.Join(root, "sys", "block", name, "device")
		if err := os.MkdirAll(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, "subsysnqn"), []byte(nqn+"\n"), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	add("nvme1c3n1")
	if d, _, ok := n.findDevice(nqn); ok {
		t.Fatalf("a path entry is not a disk: %s", d)
	}
	add("nvme1n1")
	d, c, ok := n.findDevice(nqn)
	if !ok || filepath.Base(d) != "nvme1n1" || filepath.Base(c) != "nvme3" {
		t.Fatalf("got %s %s %v, want nvme1n1 nvme3", d, c, ok)
	}
}
