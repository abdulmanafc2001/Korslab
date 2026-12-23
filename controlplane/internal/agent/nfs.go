package agent

// Phase 3.5: the NFS gateway of a shared (RWX) volume runs on the node of its Nexus.
//
//	Nexus bdev --nbd_start_disk--> /dev/nbdN --mount--> <NFSDir>/<uuid> --NFS-Ganesha--> clients
//
// The file system is made once (Volume.NFS.Formatted guards against formatting twice) and
// holds both the export (<mnt>/export) and Ganesha's NFSv4 recovery records
// (<mnt>/.ganesha), so the clients' state moves with the volume and the next gateway lets
// them reclaim their opens and locks during its grace period.
//
// Failover is the Nexus's: when the Nexus moves away the old gateway is torn down (Ganesha
// stopped, file system unmounted, NBD device released) before the Nexus is stopped; a
// node that lost contact is fenced by the shards' reservations, so its writes fail even if
// its gateway still runs. Each step is idempotent and checked every reconcile pass.

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"syscall"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/schema"
)

// Gateway defaults.
const (
	DefaultNFSDir     = "/var/lib/korslab/nfs"
	DefaultGanesha    = "ganesha.nfsd"
	DefaultNFSGrace   = 30 * time.Second
	ganeshaStopWait   = 10 * time.Second
	handoffWait       = 40 * time.Second // longest wait for the old gateway of a planned move
	gatewayCmdTimeout = 2 * time.Minute  // mkfs of a large volume
	maxNBD            = 256              // NBD devices tried by name
)

// Host runs the gateway's host commands and processes. Tests inject a fake.
type Host interface {
	// Run runs a command and returns its combined output.
	Run(ctx context.Context, name string, args ...string) ([]byte, error)
	// Start starts a long-running process detached from the agent (it survives an agent
	// restart and is adopted through its pid file) and returns its pid.
	Start(name string, args []string, logFile string) (int, error)
	// Alive reports whether pid runs and its command line contains match.
	Alive(pid int, match string) bool
	// Exists reports whether path exists.
	Exists(path string) bool
	// EnsureMtab makes /etc/mtab, where NFS-Ganesha looks mounts up; containers lack it.
	EnsureMtab() error
	// Signal sends sig to pid.
	Signal(pid int, sig syscall.Signal) error
	// Mounts returns mount point -> source device of the host's mounts.
	Mounts() (map[string]string, error)
	// Probe asks the NFS server at addr (host:port) for the share: nil when it serves it,
	// errNoShare when it answers without it.
	Probe(addr string) error
}

type osHost struct{}

func (osHost) Run(ctx context.Context, name string, args ...string) ([]byte, error) {
	out, err := exec.CommandContext(ctx, name, args...).CombinedOutput()
	if err != nil {
		return out, fmt.Errorf("%s %s: %w: %s", name, strings.Join(args, " "), err, bytes.TrimSpace(out))
	}
	return out, nil
}

func (osHost) Start(name string, args []string, logFile string) (int, error) {
	lf, err := os.OpenFile(logFile, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		return 0, err
	}
	defer lf.Close()
	cmd := exec.Command(name, args...)
	cmd.Stdout, cmd.Stderr = lf, lf
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	if err := cmd.Start(); err != nil {
		return 0, err
	}
	pid := cmd.Process.Pid
	go func() { _ = cmd.Wait() }() // reap it if it exits while this agent runs
	return pid, nil
}

func (osHost) Alive(pid int, match string) bool {
	if pid <= 0 {
		return false
	}
	b, err := os.ReadFile(fmt.Sprintf("/proc/%d/cmdline", pid))
	if err != nil {
		return false
	}
	if st, err := os.ReadFile(fmt.Sprintf("/proc/%d/stat", pid)); err == nil {
		// A zombie is not serving.
		if f := strings.Fields(string(st[bytes.LastIndexByte(st, ')')+1:])); len(f) > 0 && f[0] == "Z" {
			return false
		}
	}
	return strings.Contains(strings.ReplaceAll(string(b), "\x00", " "), match)
}

func (osHost) Exists(path string) bool { _, err := os.Stat(path); return err == nil }

func (osHost) EnsureMtab() error {
	err := os.Symlink("/proc/self/mounts", "/etc/mtab")
	if errors.Is(err, os.ErrExist) {
		return nil
	}
	return err
}

func (osHost) Signal(pid int, sig syscall.Signal) error { return syscall.Kill(pid, sig) }

func (osHost) Probe(addr string) error {
	return probeNFS(addr, schema.NFSPseudoPath, 2*time.Second)
}

func (osHost) Mounts() (map[string]string, error) {
	b, err := os.ReadFile("/proc/self/mountinfo")
	if err != nil {
		return nil, err
	}
	out := map[string]string{}
	for _, line := range strings.Split(string(b), "\n") {
		// id parent major:minor root mountpoint options [optional...] - fstype source superopts
		f := strings.Fields(line)
		sep := -1
		for i, x := range f {
			if x == "-" {
				sep = i
				break
			}
		}
		if len(f) < 5 || sep < 0 || sep+2 >= len(f) {
			continue
		}
		out[unescapeMount(f[4])] = f[sep+2]
	}
	return out, nil
}

func unescapeMount(s string) string {
	if !strings.Contains(s, `\`) {
		return s
	}
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		if s[i] == '\\' && i+3 < len(s) {
			if n, err := strconv.ParseUint(s[i+1:i+4], 8, 8); err == nil {
				b.WriteByte(byte(n))
				i += 3
				continue
			}
		}
		b.WriteByte(s[i])
	}
	return b.String()
}

func (a *Agent) host() Host {
	if a.Host != nil {
		return a.Host
	}
	return osHost{}
}

func (a *Agent) nfsDir() string {
	if a.NFSDir != "" {
		return a.NFSDir
	}
	return DefaultNFSDir
}

func (a *Agent) nfsGrace() time.Duration {
	if a.NFSGrace > 0 {
		return a.NFSGrace
	}
	return DefaultNFSGrace
}

// nfsBindHost is the address the gateway serves on: --nfs-bind, else --addr's host.
func (a *Agent) nfsBindHost() string {
	if a.NFSBind != "" {
		return a.NFSBind
	}
	h, _, err := net.SplitHostPort(a.Node.Addr)
	if err != nil {
		return a.Node.Addr
	}
	return h
}

type gwPaths struct{ mnt, conf, pid, log string }

func (a *Agent) gwPaths(uuid string) gwPaths {
	d := a.nfsDir()
	return gwPaths{mnt: filepath.Join(d, uuid), conf: filepath.Join(d, uuid+".ganesha.conf"),
		pid: filepath.Join(d, uuid+".pid"), log: filepath.Join(d, uuid+".ganesha.log")}
}

// GaneshaConfig is the NFS-Ganesha configuration of one share: NFSv4 only (4.0 for
// the agent's own probe; clients should use 4.1 or later), one
// export of <mnt>/export at /share, recovery records on the volume itself.
func GaneshaConfig(bind string, port int, mnt string, grace time.Duration) string {
	g := int(grace.Seconds())
	lease := max(g*2/3, 5)
	return fmt.Sprintf(`# Written by korslab-agent (Phase 3.5); do not edit.
NFS_CORE_PARAM {
	Bind_addr = %s;
	NFS_Port = %d;
	Protocols = 4;
	Enable_NLM = false;
	Enable_RQUOTA = false;
	Clustered = false;
}
NFSV4 {
	Minor_Versions = 0, 1, 2;
	Grace_Period = %d;
	Lease_Lifetime = %d;
	RecoveryBackend = fs;
	RecoveryRoot = "%s/.ganesha";
	Only_Numeric_Owners = true;
}
NFS_KRB5 {
	Active_krb5 = false;
}
EXPORT {
	Export_Id = 1;
	Path = "%s/export";
	Pseudo = "%s";
	Access_Type = RW;
	Squash = No_Root_Squash;
	SecType = sys;
	Protocols = 4;
	Transports = TCP;
	FSAL {
		Name = VFS;
	}
}
LOG {
	Default_Log_Level = EVENT;
}
`, bind, port, g, lease, mnt, mnt, schema.NFSPseudoPath)
}

// nbdFor returns the NBD device of bdev, starting one if there is none.
func (a *Agent) nbdFor(l *local, bdev string) (string, error) {
	if dev := l.nbds[bdev]; dev != "" {
		return dev, nil
	}
	var dev string
	err := l.dp.Call("nbd_start_disk", map[string]any{"bdev_name": bdev}, &dev)
	// The data plane takes the first device without an owner. The kernel refuses one still
	// held open from before (a lazily unmounted file system of a dead data plane), so try
	// the others by name.
	for i := 0; err != nil && i < maxNBD; i++ {
		path := fmt.Sprintf("/dev/nbd%d", i)
		if !a.host().Exists(path) {
			break
		}
		if l.dp.Call("nbd_start_disk", map[string]any{"bdev_name": bdev, "nbd_device": path}, &dev) == nil {
			err = nil
		}
	}
	if err != nil {
		return "", fmt.Errorf("nbd_start_disk (is the nbd kernel module loaded?): %w", err)
	}
	if !strings.HasPrefix(dev, "/dev/nbd") {
		return "", fmt.Errorf("nbd_start_disk returned %q", dev)
	}
	l.nbds[bdev] = dev
	return dev, nil
}

func (a *Agent) readPid(path string) int {
	b, err := os.ReadFile(path)
	if err != nil {
		return 0
	}
	pid, _ := strconv.Atoi(strings.TrimSpace(string(b)))
	return pid
}

// ensureGateway brings a shared volume's gateway up on this (its Nexus) node, one step
// per pass at most where a step must wait, and publishes where it serves.
func (a *Agent) ensureGateway(ctx context.Context, l *local, v schema.Volume) error {
	err := a.startGateway(ctx, l, v)
	if err != nil {
		a.publishGateway(ctx, v, schema.NFSFailed, err.Error())
	}
	return err
}

func (a *Agent) startGateway(ctx context.Context, l *local, v schema.Volume) error {
	h := a.host()
	p := a.gwPaths(v.UUID)
	if err := os.MkdirAll(a.nfsDir(), 0o755); err != nil {
		return err
	}
	if src, ok := l.mounts[p.mnt]; ok && src != l.nbds[v.Name] {
		// Mounted from a device that is not this Nexus's (the data plane restarted): that
		// file system is dead. Tear it all down before a new NBD device is started, which
		// may well get the same name.
		a.Log.Warn("nfs gateway: stale mount", "volume", v.Name, "mounted", src, "device", l.nbds[v.Name])
		a.stopGanesha(p)
		if err := a.unmount(p.mnt); err != nil {
			return err
		}
		delete(l.mounts, p.mnt)
	}
	dev, err := a.nbdFor(l, v.Name)
	if err != nil {
		return err
	}
	if _, ok := l.mounts[p.mnt]; !ok {
		if err := a.prepareFS(ctx, v, dev); err != nil {
			return err
		}
		if err := os.MkdirAll(p.mnt, 0o755); err != nil {
			return err
		}
		mctx, cancel := context.WithTimeout(ctx, gatewayCmdTimeout)
		opts := "noatime"
		if v.NFS.FSType == schema.FSXFS {
			opts += ",nouuid" // a restored snapshot has its source's UUID
		}
		_, err := h.Run(mctx, "mount", "-t", v.NFS.FSType, "-o", opts, dev, p.mnt)
		cancel()
		if err != nil {
			return fmt.Errorf("mount: %w", err)
		}
		l.mounts[p.mnt] = dev
		a.Log.Info("nfs gateway: file system mounted", "volume", v.Name, "device", dev, "path", p.mnt)
	}
	if err := h.EnsureMtab(); err != nil {
		return err
	}
	for _, d := range []string{"export", ".ganesha"} {
		if err := os.MkdirAll(filepath.Join(p.mnt, d), 0o755); err != nil {
			return err
		}
	}
	conf := GaneshaConfig(a.nfsBindHost(), v.NFS.Port, p.mnt, a.nfsGrace())
	old, _ := os.ReadFile(p.conf)
	pid := a.readPid(p.pid)
	alive := h.Alive(pid, p.conf)
	if string(old) != conf {
		if err := os.WriteFile(p.conf, []byte(conf), 0o644); err != nil {
			return err
		}
		if alive { // new settings: restart (clients reclaim in the grace period)
			a.stopGanesha(p)
			alive = false
		}
	}
	if !alive {
		ganesha := a.Ganesha
		if ganesha == "" {
			ganesha = DefaultGanesha
		}
		_ = os.Remove(p.pid)
		npid, err := h.Start(ganesha, []string{"-F", "-f", p.conf, "-L", p.log, "-p", p.pid + ".ganesha", "-N", "NIV_EVENT"}, p.log)
		if err != nil {
			return fmt.Errorf("start %s: %w", ganesha, err)
		}
		if err := os.WriteFile(p.pid, []byte(strconv.Itoa(npid)+"\n"), 0o644); err != nil {
			return err
		}
		a.Log.Info("nfs gateway: NFS-Ganesha started", "volume", v.Name, "pid", npid, "port", v.NFS.Port)
		if g := a.gwPublished[v.UUID]; pid > 0 && g.Generation == v.Generation && g.State != schema.NFSServing {
			// The last one never got to serve. This one is a retry, at the resync pace.
			return fmt.Errorf("NFS-Ganesha exited while starting (see %s on %s); retrying", p.log, a.Node.ID)
		}
		a.publishGateway(ctx, v, schema.NFSStarting, "")
		return nil // serving once the port answers, next pass
	}
	err = h.Probe(net.JoinHostPort(a.nfsBindHost(), strconv.Itoa(v.NFS.Port)))
	if errors.Is(err, errNoShare) {
		a.stopGanesha(p) // it reads the mounts only when it starts
		return fmt.Errorf("%w (see %s on %s); restarting it", err, p.log, a.Node.ID)
	}
	if err != nil {
		a.publishGateway(ctx, v, schema.NFSStarting, "")
		return nil
	}
	a.publishGateway(ctx, v, schema.NFSServing, "")
	return nil
}

// prepareFS makes the file system on a volume not yet marked formatted. A device that
// already holds the wanted file system (formatted before a crash, never marked) is only
// marked; one holding anything else is refused, never formatted over.
func (a *Agent) prepareFS(ctx context.Context, v schema.Volume, dev string) error {
	if v.NFS.Formatted {
		return nil
	}
	h := a.host()
	cctx, cancel := context.WithTimeout(ctx, gatewayCmdTimeout)
	defer cancel()
	// -p probes the device itself (no cache); any signature (file system, partition
	// table, RAID member...) other than the wanted file system stops the format.
	out, err := h.Run(cctx, "blkid", "-p", "-o", "export", dev)
	sig := map[string]string{}
	for _, line := range strings.Split(string(out), "\n") {
		if k, val, ok := strings.Cut(strings.TrimSpace(line), "="); ok {
			sig[k] = val
		}
	}
	switch {
	case err == nil && sig["TYPE"] == v.NFS.FSType:
		// made before a crash, not yet marked
	case err == nil:
		return fmt.Errorf("device %s holds a signature (%s): refusing to format", dev, strings.TrimSpace(string(out)))
	case isBlkidNothing(err):
		args := []string{"-F", "-q", "-m", "0", "-E", "nodiscard,lazy_itable_init=1,lazy_journal_init=1", dev}
		name := "mkfs.ext4"
		if v.NFS.FSType == schema.FSXFS {
			name, args = "mkfs.xfs", []string{"-f", "-q", "-K", dev}
		}
		if _, err := h.Run(cctx, name, args...); err != nil {
			return fmt.Errorf("format: %w", err)
		}
		a.Log.Info("nfs gateway: file system made", "volume", v.Name, "fs", v.NFS.FSType, "device", dev)
	default:
		return fmt.Errorf("blkid %s: %w", dev, err)
	}
	return a.C.MarkNFSFormatted(ctx, v.UUID, a.Node.ID, v.Generation)
}

// isBlkidNothing recognizes blkid's "nothing found" exit status (2) through the wrapped
// error of osHost.Run or a fake.
func isBlkidNothing(err error) bool {
	var ee *exec.ExitError
	if errors.As(err, &ee) {
		return ee.ExitCode() == 2
	}
	return errors.Is(err, errBlkidNothing)
}

// errBlkidNothing is what a fake Host returns for a device without a signature.
var errBlkidNothing = errors.New("blkid: nothing found (exit status 2)")

func (a *Agent) publishGateway(ctx context.Context, v schema.Volume, state, msg string) {
	g := schema.NFSGateway{Node: a.Node.ID, Generation: v.Generation, State: state, Error: msg,
		Addr: net.JoinHostPort(a.nfsBindHost(), strconv.Itoa(v.NFS.Port))}
	if a.gwPublished == nil {
		a.gwPublished = map[string]schema.NFSGateway{}
	}
	if old, ok := a.gwPublished[v.UUID]; ok && old.Node == g.Node && old.Generation == g.Generation &&
		old.State == g.State && old.Error == g.Error && old.Addr == g.Addr {
		return
	}
	if err := a.C.PutNFSGateway(ctx, v.UUID, g); err != nil {
		a.Log.Warn("nfs gateway: publish", "volume", v.Name, "state", state, "err", err)
		return
	}
	a.gwPublished[v.UUID] = g
	a.Log.Info("nfs gateway: "+state, "volume", v.Name, "addr", g.Addr, "generation", g.Generation, "error", msg)
}

// awaitHandoff reports whether this node must still wait before it starts the Nexus of a
// shared volume that another live node was serving (a planned move). Starting it fences the
// old Nexus; an NFS-Ganesha still serving there would answer its clients with I/O errors
// and the file system would lose what it had not written yet. The old node's agent stops
// its gateway cleanly and then removes its record. A node that is down, or not done after
// handoffWait, is not waited for: the reservations keep it from doing harm.
func (a *Agent) awaitHandoff(ctx context.Context, v schema.Volume, nodes []cluster.NodeStatus) (bool, error) {
	g, ok, err := a.C.GetNFSGateway(ctx, v.UUID)
	if err != nil {
		return false, err
	}
	up := ok && g.Node != a.Node.ID &&
		slices.ContainsFunc(nodes, func(n cluster.NodeStatus) bool { return n.ID == g.Node && n.Up })
	if !up {
		delete(a.handoff, v.UUID)
		return false, nil
	}
	since, waiting := a.handoff[v.UUID]
	if !waiting {
		if a.handoff == nil {
			a.handoff = map[string]time.Time{}
		}
		a.handoff[v.UUID] = time.Now()
		a.Log.Info("nfs gateway: waiting for the old one to stop", "volume", v.Name, "node", g.Node)
		return true, nil // its record's removal wakes this agent
	}
	if time.Since(since) < handoffWait {
		return true, nil
	}
	a.Log.Warn("nfs gateway: the old one did not stop in time, taking over", "volume", v.Name, "node", g.Node)
	return false, nil
}

// gatewayStarting reports whether an NFS-Ganesha of this node does not answer yet.
func (a *Agent) gatewayStarting() bool {
	for _, g := range a.gwPublished {
		if g.State == schema.NFSStarting {
			return true
		}
	}
	return false
}

// stopGanesha stops the share's NFS-Ganesha (TERM, then KILL) and removes its pid file.
func (a *Agent) stopGanesha(p gwPaths) {
	h := a.host()
	pid := a.readPid(p.pid)
	if h.Alive(pid, p.conf) {
		_ = h.Signal(pid, syscall.SIGTERM)
		deadline := time.Now().Add(ganeshaStopWait)
		for h.Alive(pid, p.conf) && time.Now().Before(deadline) {
			time.Sleep(100 * time.Millisecond)
		}
		if h.Alive(pid, p.conf) {
			_ = h.Signal(pid, syscall.SIGKILL)
			for i := 0; i < 50 && h.Alive(pid, p.conf); i++ {
				time.Sleep(100 * time.Millisecond)
			}
		}
	}
	_ = os.Remove(p.pid)
}

// unmount unmounts path, lazily when the file system is busy or its device is dead.
func (a *Agent) unmount(path string) error {
	h := a.host()
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	if _, err := h.Run(ctx, "umount", path); err == nil {
		return nil
	}
	lctx, lcancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer lcancel()
	if _, err := h.Run(lctx, "umount", "-l", path); err != nil {
		return fmt.Errorf("unmount %s: %w", path, err)
	}
	return nil
}

// stopGateway tears a shared volume's gateway down on this node: NFS-Ganesha, the mount,
// the NBD device. Cheap when nothing runs here (pid file, mount table and NBD list read
// once per pass). It runs before the Nexus is stopped.
func (a *Agent) stopGateway(l *local, v schema.Volume) error {
	p := a.gwPaths(v.UUID)
	pid := a.readPid(p.pid)
	_, mounted := l.mounts[p.mnt]
	dev := l.nbds[v.Name]
	if pid == 0 && !mounted && dev == "" {
		return nil
	}
	a.stopGanesha(p)
	if mounted {
		if err := a.unmount(p.mnt); err != nil {
			return err
		}
		delete(l.mounts, p.mnt)
	}
	if dev != "" {
		if err := l.dp.Call("nbd_stop_disk", map[string]any{"nbd_device": dev}, nil); err != nil && !isNoEnt(err) {
			return fmt.Errorf("nbd_stop_disk %s: %w", dev, err)
		}
		delete(l.nbds, v.Name)
	}
	_ = os.Remove(p.mnt) // an empty mount point
	if a.gwPublished != nil {
		delete(a.gwPublished, v.UUID)
	}
	a.Log.Info("nfs gateway stopped", "volume", v.Name, "device", dev)
	return nil
}

// readGatewayLocal fills the NBD devices (by bdev) and the host mounts into l.
func (a *Agent) readGatewayLocal(l *local) {
	l.nbds = map[string]string{}
	var disks []struct {
		Device string `json:"nbd_device"`
		Bdev   string `json:"bdev_name"`
	}
	if err := l.dp.Call("nbd_get_disks", nil, &disks); err == nil {
		for _, d := range disks {
			l.nbds[d.Bdev] = d.Device
		}
	}
	l.mounts = map[string]string{}
	if m, err := a.host().Mounts(); err == nil {
		prefix := a.nfsDir() + string(os.PathSeparator)
		for path, src := range m {
			if strings.HasPrefix(path, prefix) {
				l.mounts[path] = src
			}
		}
	}
}

// guardGateways kills this node's NFS-Ganesha processes the moment the data plane goes
// away, until ctx ends. Their file systems are dead then: a server that lived on would
// answer the clients with I/O errors, while without a server they wait (hard mounts) and
// go on with the next gateway. An open connection to the data plane's RPC socket ends with
// its process, so no polling delay is involved.
func (a *Agent) guardGateways(ctx context.Context) {
	for ctx.Err() == nil {
		if conn, err := net.DialTimeout("unix", a.RPC, 2*time.Second); err == nil {
			stop := context.AfterFunc(ctx, func() { conn.Close() })
			_, _ = conn.Read(make([]byte, 1)) // nothing is ever sent: returns when it ends
			stop()
			conn.Close()
		}
		if ctx.Err() != nil {
			return
		}
		a.killGateways()
		select {
		case <-ctx.Done():
		case <-time.After(time.Second):
		}
	}
}

func (a *Agent) killGateways() {
	pids, _ := filepath.Glob(filepath.Join(a.nfsDir(), "*.pid"))
	for _, f := range pids {
		p := a.gwPaths(strings.TrimSuffix(filepath.Base(f), ".pid"))
		if pid := a.readPid(p.pid); a.host().Alive(pid, p.conf) {
			_ = a.host().Signal(pid, syscall.SIGKILL)
			a.Log.Warn("nfs gateway: data plane gone, NFS-Ganesha killed", "pid", pid, "config", p.conf)
		}
	}
}
