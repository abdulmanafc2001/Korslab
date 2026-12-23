package csi

import (
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"

	"github.com/container-storage-interface/spec/lib/go/csi"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"

	"korslab/controlplane/internal/kube"
	"korslab/controlplane/internal/schema"
)

// fakeKube is the part of the API server the driver uses, for namespace "ns".
type fakeKube struct {
	patches int
	mu      sync.Mutex
	nextIP  int
	objs    map[string]map[string]any // path -> object
	fail    bool                      // answer 500
}

func newFakeKube(t *testing.T) (*fakeKube, *kube.Client) {
	t.Helper()
	f := &fakeKube{objs: map[string]map[string]any{}}
	srv := httptest.NewServer(f)
	t.Cleanup(srv.Close)
	return f, &kube.Client{Base: srv.URL, Namespace: "ns", Token: func() string { return "tok" }}
}

const (
	fakeServices = "/api/v1/namespaces/ns/services"
	fakeSlices   = "/apis/discovery.k8s.io/v1/namespaces/ns/endpointslices"
)

func (f *fakeKube) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	f.mu.Lock()
	defer f.mu.Unlock()
	reply := func(code int, v any) {
		w.WriteHeader(code)
		_ = json.NewEncoder(w).Encode(v)
	}
	if f.fail || r.Header.Get("Authorization") != "Bearer tok" {
		reply(500, map[string]string{"message": "fake failure"})
		return
	}
	switch r.Method {
	case http.MethodPatch:
		f.patches++
		if r.Header.Get("Content-Type") != "application/apply-patch+yaml" || r.URL.Query().Get("fieldManager") == "" {
			reply(415, map[string]string{"message": "not a server-side apply"})
			return
		}
		var o map[string]any
		if err := json.NewDecoder(r.Body).Decode(&o); err != nil {
			reply(400, map[string]string{"message": err.Error()})
			return
		}
		if strings.HasPrefix(r.URL.Path, fakeServices+"/") {
			spec := o["spec"].(map[string]any)
			if old := f.objs[r.URL.Path]; old != nil {
				spec["clusterIP"] = old["spec"].(map[string]any)["clusterIP"]
			} else {
				f.nextIP++
				spec["clusterIP"] = fmt.Sprintf("10.96.0.%d", f.nextIP)
			}
		}
		f.objs[r.URL.Path] = o
		reply(200, o)
	case http.MethodGet:
		if r.URL.Path == fakeServices {
			items := []any{}
			for p, o := range f.objs {
				if strings.HasPrefix(p, fakeServices+"/") {
					items = append(items, o)
				}
			}
			reply(200, map[string]any{"items": items})
			return
		}
		fallthrough
	case http.MethodDelete:
		o, ok := f.objs[r.URL.Path]
		if !ok {
			reply(404, map[string]string{"message": "not found"})
			return
		}
		if r.Method == http.MethodDelete {
			delete(f.objs, r.URL.Path)
		}
		reply(200, o)
	}
}

func (f *fakeKube) count() int { f.mu.Lock(); defer f.mu.Unlock(); return len(f.objs) }

func (f *fakeKube) patchCount() int { f.mu.Lock(); defer f.mu.Unlock(); return f.patches }

// endpoint returns the slice's one endpoint as "ip:port ready", or "none".
func (f *fakeKube) endpoint(uuid string) string {
	f.mu.Lock()
	defer f.mu.Unlock()
	o := f.objs[fakeSlices+"/"+kube.ServiceName(uuid)]
	if o == nil {
		return "missing"
	}
	eps := o["endpoints"].([]any)
	if len(eps) == 0 {
		return "none"
	}
	e := eps[0].(map[string]any)
	return fmt.Sprintf("%v:%v %v", e["addresses"].([]any)[0], o["ports"].([]any)[0].(map[string]any)["port"],
		e["conditions"].(map[string]any)["ready"])
}

func rwxMount(fs string) *csi.VolumeCapability {
	return &csi.VolumeCapability{AccessType: &csi.VolumeCapability_Mount{Mount: &csi.VolumeCapability_MountVolume{FsType: fs}},
		AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_MULTI_NODE_MULTI_WRITER}}
}

func createReq(name string, vc *csi.VolumeCapability) *csi.CreateVolumeRequest {
	return &csi.CreateVolumeRequest{Name: name, CapacityRange: &csi.CapacityRange{RequiredBytes: 512 << 20},
		Parameters: map[string]string{"replicas": "2"}, VolumeCapabilities: []*csi.VolumeCapability{vc}}
}

func TestControllerNFSVolume(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, ctrl, _ := upCSICluster(t, 3)
	simulateAgents(t, ctx, c)
	fk, kc := newFakeKube(t)
	ctrl.Kube = kc

	block := &csi.VolumeCapability{AccessType: &csi.VolumeCapability_Block{Block: &csi.VolumeCapability_BlockVolume{}},
		AccessMode: &csi.VolumeCapability_AccessMode{Mode: csi.VolumeCapability_AccessMode_MULTI_NODE_MULTI_WRITER}}
	if _, err := ctrl.CreateVolume(ctx, createReq("bad", block)); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("RWX block volume: %v (want InvalidArgument)", err)
	}
	if _, err := ctrl.CreateVolume(ctx, createReq("bad", rwxMount("btrfs"))); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("btrfs: %v (want InvalidArgument)", err)
	}

	small := createReq("bad", rwxMount("xfs"))
	small.CapacityRange.RequiredBytes = 100 << 20
	if _, err := ctrl.CreateVolume(ctx, small); status.Code(err) != codes.OutOfRange {
		t.Fatalf("100 MiB xfs: %v (want OutOfRange)", err)
	}

	resp, err := ctrl.CreateVolume(ctx, createReq("shared", rwxMount("xfs")))
	if err != nil {
		t.Fatal(err)
	}
	id := resp.Volume.VolumeId
	if resp.Volume.VolumeContext["nfs"] != "true" {
		t.Fatalf("volume context: %v", resp.Volume.VolumeContext)
	}
	st, err := c.GetVolume(ctx, id)
	if err != nil || st.NFS == nil || st.NFS.FSType != schema.FSXFS {
		t.Fatalf("volume: %+v, %v", st.Volume, err)
	}
	if again, err := ctrl.CreateVolume(ctx, createReq("shared", rwxMount("xfs"))); err != nil || again.Volume.VolumeId != id {
		t.Fatalf("idempotent create: %v, %v", again, err)
	}
	rwo := rwxMount("ext4")
	rwo.AccessMode.Mode = csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER
	if _, err := ctrl.CreateVolume(ctx, createReq("shared", rwo)); status.Code(err) != codes.AlreadyExists {
		t.Fatalf("same name as RWO: %v (want AlreadyExists)", err)
	}

	// Two nodes publish at once; both get the Service's address, nothing is attached.
	for _, node := range []string{"k1", "k2"} {
		pub, err := ctrl.ControllerPublishVolume(ctx, &csi.ControllerPublishVolumeRequest{VolumeId: id, NodeId: node, VolumeCapability: rwxMount("")})
		if err != nil {
			t.Fatal(err)
		}
		pc := pub.PublishContext
		if pc[pcNFSServer] != "10.96.0.1" || pc[pcNFSPort] != "2049" || pc[pcNFSPath] != schema.NFSPseudoPath || pc["subnqn"] != "" {
			t.Fatalf("publish context: %v", pc)
		}
	}
	if st, _ = c.GetVolume(ctx, id); st.AttachedNode != "" {
		t.Fatalf("shared volume was attached: %q", st.AttachedNode)
	}

	sync := func(want string) {
		t.Helper()
		if err := ctrl.SyncNFSEndpoints(ctx); err != nil {
			t.Fatal(err)
		}
		if got := fk.endpoint(id); got != want {
			t.Fatalf("endpoint %q, want %q", got, want)
		}
	}
	sync("none")
	put := func(state string) {
		t.Helper()
		if err := c.PutNFSGateway(ctx, id, schema.NFSGateway{Node: st.NexusNode, Generation: st.Generation,
			Addr: "10.0.0.1:20490", State: state}); err != nil {
			t.Fatal(err)
		}
	}
	put(schema.NFSStarting)
	sync("10.0.0.1:20490 false")
	put(schema.NFSServing)
	sync("10.0.0.1:20490 true")
	// A pass after an etcd change writes only what moved.
	applied := map[string]kube.Endpoint{}
	for i, want := range []int{2, 0} {
		before := fk.patchCount()
		if err := ctrl.syncNFSEndpoints(ctx, applied, false); err != nil {
			t.Fatal(err)
		}
		if n := fk.patchCount() - before; n != want {
			t.Fatalf("pass %d wrote %d objects, want %d", i, n, want)
		}
	}
	put(schema.NFSFailed)
	sync("none")
	put(schema.NFSServing)
	// The Nexus moved on: the old gateway's record no longer counts.
	if _, err := c.ClaimNexus(ctx, id, st.NexusNode); err != nil {
		t.Fatal(err)
	}
	sync("none")

	if _, err := ctrl.ControllerExpandVolume(ctx, &csi.ControllerExpandVolumeRequest{VolumeId: id,
		CapacityRange: &csi.CapacityRange{RequiredBytes: 1 << 30}}); status.Code(err) != codes.FailedPrecondition {
		t.Fatalf("expand: %v (want FailedPrecondition)", err)
	}
	val, err := ctrl.ValidateVolumeCapabilities(ctx, &csi.ValidateVolumeCapabilitiesRequest{VolumeId: id,
		VolumeCapabilities: []*csi.VolumeCapability{rwxMount("")}})
	if err != nil || val.Confirmed == nil {
		t.Fatalf("validate RWX mount: %+v, %v", val, err)
	}
	val, err = ctrl.ValidateVolumeCapabilities(ctx, &csi.ValidateVolumeCapabilitiesRequest{VolumeId: id,
		VolumeCapabilities: []*csi.VolumeCapability{block}})
	if err == nil && val.Confirmed != nil {
		t.Fatal("RWX block was confirmed")
	}

	// A Service whose volume is gone is collected, the live one stays.
	if _, err := kc.ApplyService(ctx, "stray", "stray"); err != nil {
		t.Fatal(err)
	}
	sync("none")
	if _, err := kc.ServiceIP(ctx, "stray"); err == nil {
		t.Fatal("stray Service was not removed")
	}
	if ip, err := kc.ServiceIP(ctx, id); err != nil || ip != "10.96.0.1" {
		t.Fatalf("live Service: %q, %v", ip, err)
	}

	if _, err := ctrl.ControllerUnpublishVolume(ctx, &csi.ControllerUnpublishVolumeRequest{VolumeId: id, NodeId: "k1"}); err != nil {
		t.Fatal(err)
	}
	if _, err := ctrl.DeleteVolume(ctx, &csi.DeleteVolumeRequest{VolumeId: id}); err != nil {
		t.Fatal(err)
	}
	if n := fk.count(); n != 0 {
		t.Fatalf("%d Kubernetes objects left after delete: %v", n, fk.objs)
	}

	// The API server is down: publish reports it as retryable.
	resp, err = ctrl.CreateVolume(ctx, createReq("shared2", rwxMount("")))
	if err != nil {
		t.Fatal(err)
	}
	fk.mu.Lock()
	fk.fail = true
	fk.mu.Unlock()
	if _, err := ctrl.ControllerPublishVolume(ctx, &csi.ControllerPublishVolumeRequest{VolumeId: resp.Volume.VolumeId,
		NodeId: "k1", VolumeCapability: rwxMount("")}); status.Code(err) != codes.Unavailable {
		t.Fatalf("publish without API server: %v (want Unavailable)", err)
	}
}

// Without Kubernetes Services the publish context carries the gateway's own address, once
// it serves.
func TestControllerNFSBareMetal(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, ctrl, _ := upCSICluster(t, 2)
	simulateAgents(t, ctx, c)
	vc := rwxMount("ext4")
	vc.AccessMode.Mode = csi.VolumeCapability_AccessMode_SINGLE_NODE_WRITER
	req := createReq("shared", vc)
	req.Parameters["nfs"] = "true" // shared by StorageClass parameter
	resp, err := ctrl.CreateVolume(ctx, req)
	if err != nil {
		t.Fatal(err)
	}
	id := resp.Volume.VolumeId
	pub := func() (*csi.ControllerPublishVolumeResponse, error) {
		return ctrl.ControllerPublishVolume(ctx, &csi.ControllerPublishVolumeRequest{VolumeId: id, NodeId: "k1", VolumeCapability: vc})
	}
	if _, err := pub(); status.Code(err) != codes.Unavailable {
		t.Fatalf("publish before the gateway serves: %v (want Unavailable)", err)
	}
	st, err := c.GetVolume(ctx, id)
	if err != nil {
		t.Fatal(err)
	}
	if err := c.PutNFSGateway(ctx, id, schema.NFSGateway{Node: st.NexusNode, Generation: st.Generation,
		Addr: "[fd00::1]:20490", State: schema.NFSServing}); err != nil {
		t.Fatal(err)
	}
	p, err := pub()
	if err != nil || p.PublishContext[pcNFSServer] != "fd00::1" || p.PublishContext[pcNFSPort] != "20490" {
		t.Fatalf("publish: %v, %v", p, err)
	}
}

func TestNodeNFSLifecycle(t *testing.T) {
	ctx := context.Background()
	fe, fm := &fakeExec{}, newFakeMounter()
	n, root, _ := setupNode(t, fe, fm, "nqn.x")
	staging, target := filepath.Join(root, "stage"), filepath.Join(root, "target")
	vc := rwxMount("ext4")
	vc.GetMount().MountFlags = []string{"nconnect=4"}
	req := &csi.NodeStageVolumeRequest{VolumeId: "vol-n", StagingTargetPath: staging, VolumeCapability: vc,
		PublishContext: map[string]string{pcNFSServer: "10.96.0.7", pcNFSPort: "2049", pcNFSPath: "/share"}}
	for range 2 { // the second is a retry
		if _, err := n.NodeStageVolume(ctx, req); err != nil {
			t.Fatal(err)
		}
	}
	if len(fm.mounts) != 1 || !strings.HasPrefix(fm.mounts[0], "mount:10.96.0.7:/share:"+staging+":nfs4:") ||
		!strings.Contains(fm.mounts[0], "vers=4.1") || !strings.Contains(fm.mounts[0], "port=2049 hard") ||
		!strings.HasSuffix(fm.mounts[0], "nconnect=4]") {
		t.Fatalf("mounts: %v", fm.mounts)
	}
	if _, err := n.NodePublishVolume(ctx, &csi.NodePublishVolumeRequest{VolumeId: "vol-n", StagingTargetPath: staging,
		TargetPath: target, VolumeCapability: vc}); err != nil {
		t.Fatal(err)
	}
	if fm.mounted[target] != staging {
		t.Fatalf("publish: %v", fm.mounted)
	}
	if _, err := n.NodeExpandVolume(ctx, &csi.NodeExpandVolumeRequest{VolumeId: "vol-n", VolumePath: target}); err != nil {
		t.Fatal(err)
	}
	if _, err := n.NodeUnpublishVolume(ctx, &csi.NodeUnpublishVolumeRequest{VolumeId: "vol-n", TargetPath: target}); err != nil {
		t.Fatal(err)
	}
	if _, err := n.NodeUnstageVolume(ctx, &csi.NodeUnstageVolumeRequest{VolumeId: "vol-n", StagingTargetPath: staging}); err != nil {
		t.Fatal(err)
	}
	if len(fm.mounted) != 0 {
		t.Fatalf("mounts left: %v", fm.mounted)
	}
	if fe.has("nvme") || fe.has("mkfs") || fe.has("blkid") || fe.has("resize2fs") {
		t.Fatalf("block device commands ran for an NFS volume: %v", fe.calls)
	}
	if _, err := os.Stat(n.statePath("vol-n")); !os.IsNotExist(err) {
		t.Fatalf("state file left: %v", err)
	}

	// IPv6 servers are bracketed; a bad port is refused before anything is mounted.
	req.VolumeId, req.StagingTargetPath = "vol-6", filepath.Join(root, "stage6")
	req.PublishContext[pcNFSServer] = "fd00::1"
	if _, err := n.NodeStageVolume(ctx, req); err != nil {
		t.Fatal(err)
	}
	if got := fm.mounted[req.StagingTargetPath]; got != "[fd00::1]:/share" {
		t.Fatalf("IPv6 source %q", got)
	}
	req.VolumeId, req.PublishContext[pcNFSPort] = "vol-7", "99999"
	if _, err := n.NodeStageVolume(ctx, req); status.Code(err) != codes.InvalidArgument {
		t.Fatalf("bad port: %v", err)
	}
}
