package agent

import (
	"context"
	"errors"
	"io"
	"log/slog"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/schema"
)

// fakeHost plays the gateway's host: block signatures per device, mounts, processes and
// a port probe. Every command is also noted in the fake data plane's call log, so tests
// can check the order of host and data plane steps.
type fakeHost struct {
	mu      sync.Mutex
	dp      *fakeDP
	sig     map[string]string // device -> blkid TYPE ("" = nothing)
	mounts  map[string]string // mount point -> device
	procs   map[int]string    // pid -> command line
	nextPid int
	serving bool // the probe answers once a process runs
	noShare bool // it answers without the export
	cmds    []string
}

func newFakeHost(dp *fakeDP) *fakeHost {
	return &fakeHost{dp: dp, sig: map[string]string{}, mounts: map[string]string{}, procs: map[int]string{},
		nextPid: 1000, serving: true}
}

func (h *fakeHost) Run(ctx context.Context, name string, args ...string) ([]byte, error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	line := name + " " + strings.Join(args, " ")
	h.cmds = append(h.cmds, line)
	h.dp.note("host:" + line)
	last := args[len(args)-1]
	switch name {
	case "blkid":
		if t := h.sig[last]; t != "" {
			return []byte("DEVNAME=" + last + "\nTYPE=" + t + "\n"), nil
		}
		return nil, errBlkidNothing
	case "mkfs.ext4":
		h.sig[last] = "ext4"
	case "mkfs.xfs":
		h.sig[last] = "xfs"
	case "mount":
		dev, mnt := args[len(args)-2], last
		h.mounts[mnt] = dev
	case "umount":
		delete(h.mounts, last)
	}
	return nil, nil
}

func (h *fakeHost) Start(name string, args []string, logFile string) (int, error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.nextPid++
	line := name + " " + strings.Join(args, " ")
	h.procs[h.nextPid] = line
	h.cmds = append(h.cmds, "start "+line)
	h.dp.note("host:start " + name)
	return h.nextPid, nil
}

func (h *fakeHost) Alive(pid int, match string) bool {
	h.mu.Lock()
	defer h.mu.Unlock()
	cl, ok := h.procs[pid]
	return ok && strings.Contains(cl, match)
}

func (h *fakeHost) Exists(path string) bool { return path < "/dev/nbd4" }

func (h *fakeHost) EnsureMtab() error { return nil }

func (h *fakeHost) Signal(pid int, sig syscall.Signal) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	delete(h.procs, pid)
	h.dp.note("host:kill")
	return nil
}

func (h *fakeHost) Mounts() (map[string]string, error) {
	h.mu.Lock()
	defer h.mu.Unlock()
	out := map[string]string{}
	for k, v := range h.mounts {
		out[k] = v
	}
	return out, nil
}

func (h *fakeHost) Probe(addr string) error {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.noShare {
		return errNoShare
	}
	if !h.serving || len(h.procs) == 0 {
		return errors.New("connection refused")
	}
	return nil
}

func (h *fakeHost) count(prefix string) int {
	h.mu.Lock()
	defer h.mu.Unlock()
	n := 0
	for _, c := range h.cmds {
		if strings.HasPrefix(c, prefix) {
			n++
		}
	}
	return n
}

func (h *fakeHost) running() int {
	h.mu.Lock()
	defer h.mu.Unlock()
	return len(h.procs)
}

func (h *fakeHost) killAll() {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.procs = map[int]string{}
}

// TestNFSGateway runs a shared volume's gateway through the agent: format once, mount,
// NFS-Ganesha, serving record; idempotent passes; a crashed Ganesha restarts; a data plane
// restart remounts from the new NBD device without formatting; a Nexus move tears the
// gateway down before the Nexus stops; a foreign signature is never formatted over.
func TestNFSGateway(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, err := cluster.Dial([]string{startAgentEtcd(t)}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	var node schema.Node
	for _, n := range []schema.Node{{ID: "node-0", Rack: "r0", WeightTB: 1, Addr: "127.0.0.1:4420"},
		{ID: "node-1", Rack: "r1", WeightTB: 1, Addr: "127.0.0.2:4420"}} {
		if _, err := c.RegisterNode(ctx, n); err != nil {
			t.Fatal(err)
		}
		go func(id string) { _ = c.Heartbeat(ctx, id, "test", 5*time.Second, nil) }(n.ID)
	}
	deadline := time.Now().Add(5 * time.Second)
	for {
		ns, _ := c.ListNodes(ctx)
		if len(ns) == 2 && ns[0].Up && ns[1].Up {
			node = ns[0].Node
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("nodes did not come up")
		}
		time.Sleep(20 * time.Millisecond)
	}
	dp := startFakeDP(t)
	host := newFakeHost(dp)
	dir := t.TempDir()
	a := &Agent{Node: node, C: c, RPC: dp.path, CommitSock: filepath.Join(t.TempDir(), "commit.sock"),
		Log: slog.New(slog.NewTextHandler(io.Discard, nil)), Host: host, NFSDir: dir, NFSGrace: 12 * time.Second}
	reconcile := func(what string) {
		t.Helper()
		if err := a.Reconcile(ctx); err != nil {
			t.Fatalf("reconcile (%s): %v", what, err)
		}
	}
	gw := func(uuid string) schema.NFSGateway {
		t.Helper()
		g, ok, err := c.GetNFSGateway(ctx, uuid)
		if err != nil || !ok {
			t.Fatalf("gateway record: %v %v", ok, err)
		}
		return g
	}

	// The one copy must land on node-0: no agent runs on node-1 yet.
	if err := c.SetAdmin(ctx, "node-1", schema.AdminOut); err != nil {
		t.Fatal(err)
	}
	v, err := c.CreateVolume(ctx, cluster.CreateVolumeOpts{Name: "share", SizeBytes: 64 << 20, Replicas: 1,
		NexusNode: "node-0", NFS: &cluster.NFSOpts{}})
	if err != nil {
		t.Fatal(err)
	}
	// Shard, Nexus, NBD, format, mount, Ganesha started. How many passes the shard and the
	// Nexus take depends on when the pass sees its own records.
	starts := func(n int) func() bool { return func() bool { return host.count("start ") == n } }
	until := func(what string, done func() bool) {
		t.Helper()
		for range 10 {
			reconcile(what)
			if done() {
				return
			}
		}
		t.Fatalf("%s: not done after 10 passes", what)
	}
	until("gateway", starts(1))
	if !a.gatewayStarting() {
		t.Fatal("the gateway should be starting")
	}
	host.killAll() // it exits before it serves: reported and retried
	if err := a.Reconcile(ctx); err == nil || !strings.Contains(err.Error(), "exited while starting") {
		t.Fatalf("Ganesha exited while starting: %v", err)
	}
	if g := gw(v.UUID); g.State != schema.NFSFailed {
		t.Fatalf("gateway %+v, want failed", g)
	}
	host.noShare = true // it answers but has no export: stopped, never called serving
	if err := a.Reconcile(ctx); !errors.Is(err, errNoShare) || host.running() != 0 {
		t.Fatalf("Ganesha without the share: %v, %d running", err, host.running())
	}
	host.noShare = false
	if err := a.Reconcile(ctx); err != nil && !strings.Contains(err.Error(), "exited while starting") {
		t.Fatal(err)
	}
	reconcile("serving") // the share answers
	if a.gatewayStarting() {
		t.Fatal("the gateway should be serving")
	}
	g := gw(v.UUID)
	if g.State != schema.NFSServing || g.Node != "node-0" || g.Addr != "127.0.0.1:20490" {
		t.Fatalf("gateway %+v", g)
	}
	st, _ := c.GetVolume(ctx, v.UUID)
	if !st.NFS.Formatted || g.Generation != st.Generation {
		t.Fatalf("after start: formatted %v, record generation %d, volume %d", st.NFS.Formatted, g.Generation, st.Generation)
	}
	mnt := filepath.Join(dir, v.UUID)
	if host.mounts[mnt] != "/dev/nbd0" || host.count("mkfs.ext4") != 1 || host.count("start ganesha.nfsd") != 3 {
		t.Fatalf("mounts %v, mkfs %d, starts %d", host.mounts, host.count("mkfs.ext4"), host.count("start ganesha.nfsd"))
	}
	conf, err := os.ReadFile(filepath.Join(dir, v.UUID+".ganesha.conf"))
	if err != nil {
		t.Fatal(err)
	}
	for _, want := range []string{"NFS_Port = 20490;", "Bind_addr = 127.0.0.1;", `Path = "` + mnt + `/export";`,
		`RecoveryRoot = "` + mnt + `/.ganesha";`, "Grace_Period = 12;", "Pseudo = \"/share\";", "Clustered = false;"} {
		if !strings.Contains(string(conf), want) {
			t.Errorf("ganesha config lacks %q:\n%s", want, conf)
		}
	}
	if s, ok := dp.subsystem(a.VolumeNQN(v.Name)); ok {
		t.Fatalf("a shared volume must not be exported as a block device: %+v", s)
	}

	reconcile("idempotent")
	if host.count("mkfs") != 1 || host.count("start ") != 3 || host.count("mount ") != 1 {
		t.Fatalf("a quiet pass changed something: %v", host.cmds)
	}

	host.killAll() // Ganesha crashed
	reconcile("ganesha crashed")
	if host.count("start ") != 4 {
		t.Fatalf("Ganesha not restarted: %v", host.cmds)
	}

	// The data plane's process ends: the guard kills Ganesha at once.
	gctx, gstop := context.WithCancel(ctx)
	guarded := make(chan struct{})
	go func() { a.guardGateways(gctx); close(guarded) }()
	time.Sleep(100 * time.Millisecond)
	if n := host.running(); n != 1 {
		t.Fatalf("%d gateways run while the data plane is up, want 1", n)
	}
	dp.dropConns()
	for end := time.Now().Add(5 * time.Second); host.running() != 0; time.Sleep(10 * time.Millisecond) {
		if time.Now().After(end) {
			t.Fatal("Ganesha outlived the data plane")
		}
	}
	gstop()
	<-guarded

	// Data plane restarted: the old NBD device is gone and the kernel still refuses it. The
	// dead mount goes before the new device is started.
	dp.restartNBD()
	before := len(dp.callLog())
	reconcile("data plane restarted")
	after := dp.callLog()[before:]
	iu := slices.IndexFunc(after, func(ev string) bool { return strings.HasPrefix(ev, "host:umount") })
	if in := slices.Index(after, "nbd_start_disk"); iu < 0 || in < iu {
		t.Fatalf("new NBD device before the dead mount was removed: %v", after)
	}
	if host.mounts[mnt] != "/dev/nbd1" || host.count("mkfs") != 1 || host.count("umount") < 1 {
		t.Fatalf("remount after data plane restart: mounts %v, cmds %v", host.mounts, host.cmds)
	}

	// The Nexus moves away: Ganesha, mount and NBD go before the Nexus is deleted.
	if _, err := c.MoveNexus(ctx, v.UUID, "node-1"); err != nil {
		t.Fatal(err)
	}
	// node-1 must not start the Nexus (which would fence node-0's) while node-0 serves.
	ns, err := c.ListNodes(ctx)
	if err != nil {
		t.Fatal(err)
	}
	b := &Agent{Node: ns[1].Node, C: c, Log: a.Log}
	moved, _ := c.GetVolume(ctx, v.UUID)
	waits := func(what string, want bool) {
		t.Helper()
		if wait, err := b.awaitHandoff(ctx, moved.Volume, ns); err != nil || wait != want {
			t.Fatalf("%s: wait %v err %v, want %v", what, wait, err, want)
		}
	}
	waits("old gateway serving", true)
	waits("still serving", true)
	b.handoff[v.UUID] = time.Now().Add(-handoffWait)
	waits("never stopped", false)
	delete(b.handoff, v.UUID)
	ns[0].Up = false
	waits("old node down", false)
	ns[0].Up = true
	waits("back up", true)
	reconcile("nexus moved")
	waits("old gateway stopped", false)
	if g, ok, err := c.GetNFSGateway(ctx, v.UUID); ok || err != nil {
		t.Fatalf("the stopped gateway's record is left: %+v %v", g, err)
	}
	log := dp.callLog()
	iKill, iUmount, iNBD, iDel := -1, -1, -1, -1
	for i, ev := range log {
		switch {
		case ev == "host:kill":
			iKill = i
		case strings.HasPrefix(ev, "host:umount"):
			iUmount = i
		case ev == "nbd_stop_disk":
			iNBD = i
		case ev == "nvx_rvol_delete":
			iDel = i
		}
	}
	if iDel < 0 || !(iKill < iUmount && iUmount < iNBD && iNBD < iDel) {
		t.Fatalf("teardown order kill %d umount %d nbd_stop %d rvol_delete %d:\n%s", iKill, iUmount, iNBD, iDel,
			strings.Join(log[max(0, len(log)-12):], "\n"))
	}
	if len(host.mounts) != 0 || len(host.procs) != 0 {
		t.Fatalf("left behind: mounts %v procs %v", host.mounts, host.procs)
	}
	if _, err := os.Stat(filepath.Join(dir, v.UUID+".pid")); !errors.Is(err, os.ErrNotExist) {
		t.Fatal("pid file left behind")
	}

	// A device that holds something else is never formatted; the error is published.
	w, err := c.CreateVolume(ctx, cluster.CreateVolumeOpts{Name: "foreign", SizeBytes: 64 << 20, Replicas: 1,
		NexusNode: "node-0", NFS: &cluster.NFSOpts{}})
	if err != nil {
		t.Fatal(err)
	}
	host.sig["/dev/nbd2"] = "xfs"
	mkfs := host.count("mkfs")
	for range 10 {
		if err = a.Reconcile(ctx); err != nil {
			break
		}
	}
	if err == nil || !strings.Contains(err.Error(), "refusing to format") {
		t.Fatalf("foreign signature: %v", err)
	}
	if host.count("mkfs") != mkfs {
		t.Fatal("formatted over a foreign signature")
	}
	if g := gw(w.UUID); g.State != schema.NFSFailed || !strings.Contains(g.Error, "refusing") {
		t.Fatalf("failed gateway record %+v", g)
	}
	// A device that already holds the wanted file system (made before a crash) is only marked.
	host.sig["/dev/nbd2"] = "ext4"
	reconcile("existing ext4")
	if host.count("mkfs") != mkfs {
		t.Fatal("formatted an existing ext4")
	}
	if st, _ := c.GetVolume(ctx, w.UUID); !st.NFS.Formatted {
		t.Fatal("existing ext4 not marked formatted")
	}

	// Delete: the gateway goes with the volume.
	if _, err := c.DeleteVolume(ctx, w.UUID); err != nil {
		t.Fatal(err)
	}
	reconcile("delete")
	if slices.Contains(maps(host.mounts), "/dev/nbd2") || len(host.procs) != 0 {
		t.Fatalf("gateway of a deleted volume left: mounts %v procs %v", host.mounts, host.procs)
	}
}

func maps(m map[string]string) []string {
	var out []string
	for _, v := range m {
		out = append(out, v)
	}
	return out
}
