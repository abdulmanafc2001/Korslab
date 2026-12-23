// Package agent is the node agent's volume logic (Phase 2 M4): it turns the volume
// records in etcd into data-plane objects on this node, and applies the Nexus's in-sync
// commits to etcd.
//
// Reconcile (on every etcd change and every few seconds):
//   - a member node keeps a local shard volume "s-<uuid>" (volume size + Nexus metadata),
//     exports it over NVMe/TCP and publishes its shard record;
//   - the Nexus node, once every shard is ready (first start) or right away (restart),
//     claims the volume (new generation), creates the replicated volume (nvx_rvol_create
//     with commit_socket and generation, in_sync from etcd after the first start) and
//     exports it to clients;
//   - a running Nexus that is fenced, or was started for another generation, is torn
//     down and started again;
//   - a deleting volume is torn down and its shard record removed.
//
// Commit server: the data plane sends each in-sync change on a Unix socket (one JSON
// line); the agent applies it with cluster.CommitInSync and answers. The answer comes
// only from etcd, so a Nexus never acknowledges a write after a change etcd refused.
package agent

import (
	"bufio"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net"
	"os"
	"slices"
	"strings"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/dataplane"
	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/schema"
)

// MetaMB is the Nexus metadata in front of every shard (NVX_NEXUS_META_BLOCKS x 4 KiB).
const MetaMB = 4356

// DefaultNQN is the NQN prefix of every subsystem the agent exports.
const DefaultNQN = "nqn.2026-12.io.korslab"

// Agent reconciles one node.
type Agent struct {
	Node       schema.Node     // this node (Addr: NVMe/TCP listen address host:port)
	C          *cluster.Client // etcd
	RPC        string          // data-plane JSON-RPC socket
	CommitSock string          // where the data plane sends in-sync commits
	NQN        string          // subsystem NQN prefix
	Log        *slog.Logger
	Resync     time.Duration // reconcile at least this often (default 5 s)
	PRDir      string        // where the data plane persists reservations (spec 10.1); "" = not durable
	Keys       keys.Provider // KEK provider for encrypted volumes; nil = encryption unavailable
	// TLS is the cluster TLS secret (3.7); nil = this node cannot use TLS. With it the node
	// connects to TLS nodes; Node.TLS says whether its own exports use TLS too.
	TLS *keys.TLSSecret

	DownOutInterval time.Duration // M6 grace before replacing a DOWN node (default 10 min)
	RebuildInbound  int           // per-node inbound PG rebuild limit (default 4)
	RebuildOutbound int           // per-node outbound PG rebuild limit (default 4)
	RebuildQoSMbps  uint32        // rebuild bandwidth cap per target node in MB/s (0 = unlimited)
	RebuildParallel uint32        // PG rebuilds a Nexus copies at once (0 = data plane default, 8)
	NoAutoFailover  bool          // tests/manual failover: do not move a downed Nexus automatically
	NoRebalance     bool          // Phase 3.3: do not run the make-before-break rebalancer
	// RebalanceMaxMoving is the fraction of all PGs that may move at once (0 = 5%).
	RebalanceMaxMoving float64
	// SnapshotReapAfter fails a snapshot still creating this long (0 = 2 min; more than
	// the owner's own 45 s timeout).
	SnapshotReapAfter time.Duration

	QoSLeaseTTL   time.Duration         // rate-lease TTL (default 5 min)
	QoSLeaseRenew time.Duration         // rate-lease renewal interval (default 30 s)
	qosApplied    map[string]schema.QoS // limits last sent to the data plane, by volume UUID
	rbPublished   map[string]rbPublish  // rebuild progress last sent to etcd, by volume UUID

	Version string     // agent build, for korslab_agent_info (3.10)
	stats   agentStats // reconcile loop counters for /metrics (3.10)

	// NFS gateways of shared volumes (3.5).
	NFSDir      string        // mount points, Ganesha configs and pid files (default /var/lib/korslab/nfs)
	Ganesha     string        // NFS-Ganesha binary (default ganesha.nfsd)
	NFSGrace    time.Duration // NFSv4 grace period after a gateway (re)start (default 30 s)
	NFSBind     string        // address gateways serve on (default: the host of Node.Addr)
	Host        Host          // host commands; nil = the real host
	gwPublished map[string]schema.NFSGateway
	handoff     map[string]time.Time // shared volumes waiting for their old gateway, since when
}

type rbPublish struct {
	at    time.Time
	count int
}

// HostID is the node's NVMe host identifier: reservations (spec 10.1) belong to it, so it
// is derived from the node id and stays the same across restarts.
func HostID(node string) string {
	h := sha256.Sum256([]byte("korslab-nvme-host:" + node))
	h[6] = h[6]&0x0f | 0x50 // a name-based UUID
	h[8] = h[8]&0x3f | 0x80
	return fmt.Sprintf("%x-%x-%x-%x-%x", h[0:4], h[4:6], h[6:8], h[8:10], h[10:16])
}

// ShardName is the local volume holding node's copy of a volume.
func ShardName(uuid string) string { return "s-" + uuid }

// ShardNQN and VolumeNQN are the exported subsystems.
func (a *Agent) ShardNQN(uuid string) string  { return a.nqn() + ":shard-" + uuid }
func (a *Agent) VolumeNQN(name string) string { return a.nqn() + ":vol-" + name }
func (a *Agent) nqn() string {
	if a.NQN == "" {
		return DefaultNQN
	}
	return a.NQN
}

// Trid is the SPDK transport id of subsystem nqn at addr (host:port).
func Trid(addr, nqn string) (string, error) {
	host, port, err := net.SplitHostPort(addr)
	if err != nil {
		return "", fmt.Errorf("node address %q: %w", addr, err)
	}
	return fmt.Sprintf("trtype:TCP adrfam:IPv4 traddr:%s trsvcid:%s subnqn:%s", host, port, nqn), nil
}

// ---------------------------------------------------------------- commit server

type commitReq struct {
	Op         string   `json:"op"`
	UUID       string   `json:"uuid"`
	Generation uint64   `json:"generation"`
	PG         uint32   `json:"pg"`
	InSync     []uint32 `json:"in_sync"`
}

type commitResp struct {
	OK    bool   `json:"ok"`
	Stale bool   `json:"stale,omitempty"`
	Error string `json:"error,omitempty"`
}

// ServeCommits answers the data plane's in-sync commits until ctx ends.
func (a *Agent) ServeCommits(ctx context.Context) error {
	_ = os.Remove(a.CommitSock) // a socket left by an earlier agent
	l, err := net.Listen("unix", a.CommitSock)
	if err != nil {
		return err
	}
	go func() { <-ctx.Done(); l.Close() }()
	for {
		conn, err := l.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return err
		}
		go a.serveCommit(ctx, conn)
	}
}

func (a *Agent) serveCommit(ctx context.Context, conn net.Conn) {
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(30 * time.Second))
	line, err := bufio.NewReader(conn).ReadBytes('\n')
	if err != nil {
		return
	}
	var req commitReq
	resp := commitResp{}
	if err := json.Unmarshal(line, &req); err != nil || req.Op != "commit" {
		resp.Error = "bad request"
	} else {
		// The data plane gives up after 15 s; answer before that.
		cctx, cancel := context.WithTimeout(ctx, 10*time.Second)
		err = a.C.CommitInSync(cctx, req.UUID, req.Generation, req.PG, req.InSync)
		cancel()
		switch {
		case err == nil:
			resp.OK = true
			a.Log.Info("in-sync commit", "volume", req.UUID, "generation", req.Generation, "pg", req.PG,
				"in_sync", req.InSync)
		case errors.Is(err, cluster.ErrStale):
			resp.Stale, resp.Error = true, err.Error()
			a.Log.Warn("in-sync commit refused: stale generation", "volume", req.UUID,
				"generation", req.Generation)
		default:
			resp.Error = err.Error()
			a.Log.Error("in-sync commit failed", "volume", req.UUID, "err", err)
		}
	}
	b, _ := json.Marshal(resp)
	_, _ = conn.Write(append(b, '\n'))
}

// ---------------------------------------------------------------- reconcile

// Run reconciles on every etcd change and every Resync until ctx ends or the etcd watch
// fails (the caller reconnects).
func (a *Agent) Run(ctx context.Context) error {
	kick := make(chan struct{}, 1)
	wctx, cancel := context.WithCancel(ctx)
	defer cancel()
	werr := make(chan error, 1)
	go func() {
		werr <- a.C.WatchVolumes(wctx, func() {
			select {
			case kick <- struct{}{}:
			default:
			}
		})
	}()
	go a.guardGateways(wctx)
	every := a.Resync
	if every <= 0 {
		every = 5 * time.Second
	}
	t := time.NewTicker(every)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil
		case err := <-werr:
			return fmt.Errorf("etcd watch: %w", err)
		case <-kick:
		case <-t.C:
		}
		start := time.Now()
		err := a.reconcileFailures(ctx)
		a.timeLoop(loopFailures, start, err)
		if err != nil {
			a.Log.Warn("node failure reconcile", "err", err)
		}
		if !a.NoRebalance {
			start = time.Now()
			n, err := a.C.ReconcileRebalance(ctx, cluster.RebalanceOpts{MaxMovingFraction: a.RebalanceMaxMoving,
				MaxInbound: a.RebuildInbound, MaxOutbound: a.RebuildOutbound})
			a.timeLoop(loopRebalance, start, err)
			if err != nil {
				a.Log.Warn("rebalance", "err", err)
			} else if n > 0 {
				a.stats.moves.Add(uint64(n))
				a.Log.Info("rebalance moves started", "count", n)
			}
		}
		start = time.Now()
		err = a.Reconcile(ctx)
		a.timeLoop(loopVolumes, start, err)
		if err != nil {
			a.Log.Warn("reconcile", "err", err)
		}
		if a.gatewayStarting() { // look again soon: clients wait for it
			time.AfterFunc(500*time.Millisecond, func() {
				select {
				case kick <- struct{}{}:
				default:
				}
			})
		}
		reap := a.SnapshotReapAfter
		if reap <= 0 {
			reap = DefaultSnapshotReapAfter
		}
		start = time.Now()
		err = a.C.ReapSnapshots(ctx, reap)
		a.timeLoop(loopReaper, start, err)
		if err != nil {
			a.Log.Warn("snapshot reaper", "err", err)
		}
	}
}

// DefaultSnapshotReapAfter: a snapshot still creating this long lost its owner (the owner
// gives up after snapshotTimeout, and the data plane's barrier thaws on its own after
// 60 s), so any agent fails it and the members delete what they took (Phase 3.4).
const DefaultSnapshotReapAfter = 2 * time.Minute

func (a *Agent) reconcileFailures(ctx context.Context) error {
	grace := a.DownOutInterval
	if grace <= 0 {
		grace = cluster.DefaultDownOutInterval
	}
	return a.C.ReconcileFailures(ctx, cluster.RebuildOpts{
		Grace: grace, MaxInbound: a.RebuildInbound, MaxOutbound: a.RebuildOutbound,
		AutoFailover: !a.NoAutoFailover,
	})
}

// subsystemInfo is the host-allow policy of an exported NVMe/TCP subsystem.
type subsystemInfo struct {
	AllowAnyHost bool     `json:"allow_any_host"`
	Hosts        []string // host NQNs, from nvmf_get_subsystems
	Model        string   // exportModel at creation
}

// local is the data plane's state, read once per pass.
type local struct {
	dp    *dataplane.Client
	vols  map[string]dataplane.Volume // nvx_vol objects by name
	subs  map[string]subsystemInfo    // exported subsystem NQNs
	tcpOK bool
	// nodeHosts are the host NQNs of every storage node (syncTLS).
	nodeHosts []string
	nbds      map[string]string // NBD device by bdev (3.5 gateways)
	mounts    map[string]string // gateway mount point -> source device
}

func (l *local) hasVol(name string) bool { _, ok := l.vols[name]; return ok }
func (l *local) hasSub(nqn string) bool  { _, ok := l.subs[nqn]; return ok }

// Reconcile runs one pass over every volume this node takes part in.
func (a *Agent) Reconcile(ctx context.Context) error {
	vols, err := a.C.ListVolumes(ctx)
	if err != nil {
		return err
	}
	// Every volume: one whose Nexus moved away may still run here and must be stopped.
	mine := vols
	snaps, err := a.C.ListSnapshots(ctx)
	if err != nil {
		return err
	}
	if len(mine) == 0 && len(snaps) == 0 {
		return nil
	}
	dp, err := dataplane.Dial(a.RPC, time.Minute)
	if err != nil {
		return fmt.Errorf("data plane: %w", err)
	}
	defer dp.Close()
	// Before anything is exported or connected: the host identity owns the reservations,
	// and a restarted data plane reads them back when a shard is exported again.
	pc := map[string]any{"host_id": HostID(a.Node.ID)}
	if a.PRDir != "" {
		pc["ptpl_dir"] = a.PRDir
	}
	if err := dp.Call("nvx_pr_config", pc, nil); err != nil {
		return fmt.Errorf("nvx_pr_config: %w", err)
	}
	l, err := a.readLocal(dp)
	if err != nil {
		return err
	}
	if err := a.syncTLS(ctx, l); err != nil {
		return fmt.Errorf("tls: %w", err)
	}
	var errs []error
	for _, v := range mine {
		if err := a.reconcileVolume(ctx, l, v); err != nil {
			errs = append(errs, fmt.Errorf("volume %s: %w", v.Name, err))
		}
	}
	for _, st := range snaps {
		if err := a.reconcileSnapshot(ctx, l, st); err != nil {
			errs = append(errs, fmt.Errorf("snapshot %s: %w", st.Name, err))
		}
	}
	return errors.Join(errs...)
}

func memberID(v *schema.Volume, node string) uint32 {
	for _, m := range v.Members {
		if m.Node == node {
			return m.ID
		}
	}
	return 0
}

func (a *Agent) readLocal(dp *dataplane.Client) (*local, error) {
	l := &local{dp: dp, vols: map[string]dataplane.Volume{}, subs: map[string]subsystemInfo{}}
	var vols []dataplane.Volume
	if err := dp.Call("nvx_vol_list", nil, &vols); err != nil {
		return nil, fmt.Errorf("nvx_vol_list (is the pool open?): %w", err)
	}
	for _, v := range vols {
		l.vols[v.Name] = v
	}
	var subs []struct {
		NQN          string `json:"nqn"`
		AllowAnyHost bool   `json:"allow_any_host"`
		Model        string `json:"model_number"`
		Hosts        []struct {
			NQN string `json:"nqn"`
		} `json:"hosts"`
	}
	if err := dp.Call("nvmf_get_subsystems", nil, &subs); err != nil {
		return nil, err
	}
	for _, s := range subs {
		si := subsystemInfo{AllowAnyHost: s.AllowAnyHost, Model: s.Model}
		for _, h := range s.Hosts {
			si.Hosts = append(si.Hosts, h.NQN)
		}
		l.subs[s.NQN] = si
	}
	var tr []struct {
		Trtype string `json:"trtype"`
	}
	if err := dp.Call("nvmf_get_transports", nil, &tr); err != nil {
		return nil, err
	}
	for _, t := range tr {
		l.tcpOK = l.tcpOK || strings.EqualFold(t.Trtype, "TCP")
	}
	a.readGatewayLocal(l)
	return l, nil
}

func (a *Agent) reconcileVolume(ctx context.Context, l *local, v schema.Volume) error {
	id := memberID(&v, a.Node.ID)
	if v.State == schema.VolDeleting {
		var errs []error
		if v.NexusNode == a.Node.ID {
			err := a.stopNexus(l, v)
			if err == nil {
				a.qosForget(v.UUID)
				if rerr := a.C.ReleaseQoSLease(ctx, v.UUID, a.Node.ID, v.Generation); rerr != nil {
					a.Log.Warn("release qos lease", "volume", v.Name, "err", rerr)
				}
			}
			errs = append(errs, err)
		}
		if id != 0 {
			errs = append(errs, a.dropShard(ctx, l, v))
		}
		return errors.Join(errs...)
	}
	if v.NexusNode != a.Node.ID {
		// The Nexus moved (korsctl rvol move): an instance still running here is stale. Its
		// shards are reserved by the new one, so it cannot do harm; free it.
		if err := a.stopNexus(l, v); err != nil {
			return fmt.Errorf("stale nexus: %w", err)
		}
		if v.NFS != nil {
			delete(a.handoff, v.UUID)
			if err := a.C.ReleaseNFSGateway(ctx, v.UUID, a.Node.ID); err != nil {
				return fmt.Errorf("release nfs gateway: %w", err)
			}
		}
		a.qosForget(v.UUID)
	}
	if id != 0 {
		if err := a.ensureShard(ctx, l, v, id); err != nil {
			return fmt.Errorf("shard: %w", err)
		}
	} else if l.hasVol(ShardName(v.UUID)) || l.hasSub(a.ShardNQN(v.UUID)) {
		// A replaced member: no PG refers to this node any more.
		if err := a.dropShard(ctx, l, v); err != nil {
			return fmt.Errorf("stale shard: %w", err)
		}
	}
	if v.NexusNode == a.Node.ID {
		if err := a.ensureNexus(ctx, l, v); err != nil {
			return fmt.Errorf("nexus: %w", err)
		}
	}
	return nil
}

func (a *Agent) qosLeaseParams() (time.Duration, time.Duration) {
	ttl, renew := a.QoSLeaseTTL, a.QoSLeaseRenew
	if ttl <= 0 {
		ttl = cluster.DefaultQoSLeaseTTL
	}
	if renew <= 0 {
		renew = 30 * time.Second
	}
	return ttl, renew
}

func (a *Agent) qosAppliedSet(uuid string, q schema.QoS) {
	if a.qosApplied == nil {
		a.qosApplied = map[string]schema.QoS{}
	}
	a.qosApplied[uuid] = q
}

func (a *Agent) qosForget(uuid string) { delete(a.qosApplied, uuid) }

func (a *Agent) reconcileQoS(ctx context.Context, l *local, v schema.Volume, gen uint64) error {
	q := v.QoS()
	if q == (schema.QoS{}) {
		if applied, ok := a.qosApplied[v.UUID]; !ok || applied != q {
			if err := l.dp.Call("nvx_rvol_qos", map[string]any{"name": v.Name}, nil); err != nil && !isNoEnt(err) {
				return fmt.Errorf("nvx_rvol_qos clear: %w", err)
			}
			a.qosAppliedSet(v.UUID, schema.QoS{})
		}
		if err := a.C.ReleaseQoSLease(ctx, v.UUID, a.Node.ID, gen); err != nil {
			return fmt.Errorf("release qos lease: %w", err)
		}
		return nil
	}
	ttl, renew := a.qosLeaseParams()
	if _, err := a.C.EnsureQoSLease(ctx, v.UUID, a.Node.ID, gen, q, ttl, renew); err != nil {
		return fmt.Errorf("qos lease: %w", err)
	}
	if applied, ok := a.qosApplied[v.UUID]; !ok || applied != q {
		params := map[string]any{"name": v.Name, "max_iops": q.MaxIOPS,
			"max_bytes_per_sec": q.MaxBytesPerSec, "burst_iops": q.BurstIOPS}
		if err := l.dp.Call("nvx_rvol_qos", params, nil); err != nil {
			return fmt.Errorf("nvx_rvol_qos: %w", err)
		}
		a.qosAppliedSet(v.UUID, q)
	}
	return nil
}

func (a *Agent) ensureTCP(l *local) error {
	if l.tcpOK {
		return nil
	}
	if err := l.dp.Call("nvmf_create_transport", map[string]any{"trtype": "TCP"}, nil); err != nil {
		return fmt.Errorf("nvmf_create_transport: %w", err)
	}
	l.tcpOK = true
	return nil
}

// export makes bdev available as subsystem nqn on this node's address and applies the
// host allow-list. allowAny keeps legacy/M7 behavior (any host); otherwise only hosts
// may connect.
func (a *Agent) export(l *local, nqn, bdev string, allowAny bool, hosts []string) error {
	want := normalizeHosts(hosts)
	if info, ok := l.subs[nqn]; ok {
		return a.syncHosts(l, nqn, info, allowAny, want)
	}
	if err := a.ensureTCP(l); err != nil {
		return err
	}
	host, port, err := net.SplitHostPort(a.Node.Addr)
	if err != nil {
		return fmt.Errorf("node address %q: %w", a.Node.Addr, err)
	}
	serial := fmt.Sprintf("NVX%013d", time.Now().UnixNano()%1e13)
	cleanup := func() {
		_ = l.dp.Call("nvmf_delete_subsystem", map[string]any{"nqn": nqn}, nil)
	}
	if err := l.dp.Call("nvmf_create_subsystem", map[string]any{"nqn": nqn, "allow_any_host": allowAny,
		"serial_number": serial, "model_number": a.exportModel()}, nil); err != nil {
		return fmt.Errorf("nvmf_create_subsystem: %w", err)
	}
	if err := l.dp.Call("nvmf_subsystem_add_ns", map[string]any{"nqn": nqn,
		"namespace": map[string]any{"bdev_name": bdev}}, nil); err != nil {
		cleanup()
		return fmt.Errorf("nvmf_subsystem_add_ns: %w", err)
	}
	listen := map[string]any{"nqn": nqn,
		"listen_address": map[string]any{"trtype": "tcp", "adrfam": "ipv4", "traddr": host, "trsvcid": port}}
	if a.serveTLS() {
		listen["secure_channel"] = true
	}
	if err := l.dp.Call("nvmf_subsystem_add_listener", listen, nil); err != nil {
		cleanup()
		return fmt.Errorf("nvmf_subsystem_add_listener: %w", err)
	}
	for _, h := range want {
		if err := a.addHost(l, nqn, h); err != nil {
			cleanup()
			return err
		}
	}
	l.subs[nqn] = subsystemInfo{AllowAnyHost: allowAny, Hosts: want, Model: a.exportModel()}
	return nil
}

func normalizeHosts(hosts []string) []string {
	var out []string
	for _, h := range hosts {
		if h != "" && !slices.Contains(out, h) {
			out = append(out, h)
		}
	}
	slices.Sort(out)
	return out
}

// syncHosts reconciles an existing subsystem to the wanted allow-list. Desired hosts are
// added before any-any is turned off, so the attached CSI host never loses access during
// the update.
func (a *Agent) syncHosts(l *local, nqn string, info subsystemInfo, allowAny bool, want []string) error {
	have := normalizeHosts(info.Hosts)
	for _, h := range want {
		if !slices.Contains(have, h) {
			if err := a.addHost(l, nqn, h); err != nil {
				return err
			}
			have = normalizeHosts(append(have, h))
		}
	}
	if info.AllowAnyHost != allowAny {
		if err := l.dp.Call("nvmf_subsystem_allow_any_host", map[string]any{"nqn": nqn, "allow_any_host": allowAny},
			nil); err != nil {
			return fmt.Errorf("nvmf_subsystem_allow_any_host: %w", err)
		}
	}
	for _, h := range have {
		if allowAny && len(want) == 0 {
			// An allow-any subsystem needs no host entries.
		} else if slices.Contains(want, h) {
			continue
		}
		if err := l.dp.Call("nvmf_subsystem_remove_host", map[string]any{"nqn": nqn, "host": h}, nil); err != nil && !isNoEnt(err) {
			return fmt.Errorf("nvmf_subsystem_remove_host %s: %w", h, err)
		}
		have = slices.DeleteFunc(have, func(x string) bool { return x == h })
	}
	l.subs[nqn] = subsystemInfo{AllowAnyHost: allowAny, Hosts: want, Model: a.exportModel()}
	return nil
}

// exportVolume exports a volume's Nexus subsystem, restricting access to the CSI-attached
// host when the volume is attached. An unattached volume is open to any host as M7 did, or
// to none under TLS (attach it with korsctl rvol attach).
func (a *Agent) exportVolume(l *local, v schema.Volume) error {
	if v.AttachedNode == "" {
		return a.export(l, a.VolumeNQN(v.Name), v.Name, !a.serveTLS(), nil)
	}
	if v.AttachedHostNQN == "" {
		return fmt.Errorf("volume %s is attached to %s without a host NQN", v.Name, v.AttachedNode)
	}
	return a.export(l, a.VolumeNQN(v.Name), v.Name, false, []string{v.AttachedHostNQN})
}

func (a *Agent) unexport(l *local, nqn string) error {
	if _, ok := l.subs[nqn]; !ok {
		return nil
	}
	if err := l.dp.Call("nvmf_delete_subsystem", map[string]any{"nqn": nqn}, nil); err != nil {
		return fmt.Errorf("nvmf_delete_subsystem: %w", err)
	}
	delete(l.subs, nqn)
	return nil
}

func (a *Agent) ensureShard(ctx context.Context, l *local, v schema.Volume, id uint32) error {
	name := ShardName(v.UUID)
	desiredMB := v.SizeBytes>>20 + MetaMB
	if l.hasVol(name) && v.Initialized {
		// A shard left from an earlier membership of this node (retired after a failure or
		// a move; its shard record went with it) must not be reused when the node joins
		// again under a new member id: the Nexus rebuilds a new member without writing
		// all-zero grains, so old data would show where the volume now holds zeros.
		cur, err := a.C.GetVolume(ctx, v.UUID)
		if err != nil {
			return err
		}
		var rec *schema.Shard
		for i := range cur.Shards {
			if cur.Shards[i].Node == a.Node.ID {
				rec = &cur.Shards[i]
			}
		}
		if rec == nil || rec.ID != id {
			had := uint32(0)
			if rec != nil {
				had = rec.ID
			}
			a.Log.Warn("stale shard dropped: node rejoins under a new member id", "volume", v.Name,
				"member", id, "shard_record_member", had)
			if err := a.unexport(l, a.ShardNQN(v.UUID)); err != nil {
				return err
			}
			if err := l.dp.Call("nvx_vol_delete", map[string]any{"name": name}, nil); err != nil {
				return fmt.Errorf("nvx_vol_delete stale %s: %w", name, err)
			}
			delete(l.vols, name)
		}
	}
	if !l.hasVol(name) {
		// Only the restored volume's first members clone their local shard snapshot; a
		// member added later (failure replacement, rebalancer move) starts empty and the
		// Nexus copies the whole PG into it. Its node may hold no snapshot at all.
		if v.SourceSnapshot != "" && !v.Initialized {
			snapName := schema.SnapshotVolumeName(v.SourceSnapshot)
			src, ok := l.vols[snapName]
			if !ok || !src.Snapshot {
				return fmt.Errorf("source shard snapshot %s is missing on %s", snapName, a.Node.ID)
			}
			if err := l.dp.Call("nvx_vol_clone", map[string]any{"snapshot": snapName, "name": name}, nil); err != nil {
				return fmt.Errorf("nvx_vol_clone %s -> %s: %w", snapName, name, err)
			}
			l.vols[name] = dataplane.Volume{Name: name, SizeMB: src.SizeMB}
			a.Log.Info("shard cloned from snapshot", "volume", v.Name, "shard", name, "snapshot", snapName, "member", id)
		} else {
			if err := l.dp.Call("nvx_vol_create", map[string]any{"name": name,
				"size_mb": desiredMB}, nil); err != nil {
				return fmt.Errorf("nvx_vol_create %s: %w", name, err)
			}
			l.vols[name] = dataplane.Volume{Name: name, SizeMB: desiredMB}
			a.Log.Info("shard created", "volume", v.Name, "shard", name, "member", id)
		}
	}
	if cur := l.vols[name]; cur.SizeMB < desiredMB {
		if err := l.dp.Call("nvx_vol_grow", map[string]any{"name": name, "size_mb": desiredMB}, nil); err != nil {
			return fmt.Errorf("nvx_vol_grow %s to %d MiB: %w", name, desiredMB, err)
		}
		cur.SizeMB = desiredMB
		l.vols[name] = cur
		a.Log.Info("shard grown", "volume", v.Name, "shard", name, "size_mb", desiredMB)
	}
	nqn := a.ShardNQN(v.UUID)
	if err := a.exportShard(l, nqn, name); err != nil {
		return err
	}
	trid, err := Trid(a.Node.Addr, nqn)
	if err != nil {
		return err
	}
	want := schema.Shard{Node: a.Node.ID, ID: id, Trid: trid, Ready: true, SizeBytes: v.SizeBytes}
	s, err := a.C.GetVolume(ctx, v.UUID)
	if err != nil {
		return err
	}
	for _, have := range s.Shards {
		if have == want {
			return nil
		}
	}
	return a.C.PutShard(ctx, v.UUID, want)
}

func (a *Agent) dropShard(ctx context.Context, l *local, v schema.Volume) error {
	name := ShardName(v.UUID)
	if err := a.unexport(l, a.ShardNQN(v.UUID)); err != nil {
		return err
	}
	if l.hasVol(name) {
		if err := l.dp.Call("nvx_vol_delete", map[string]any{"name": name}, nil); err != nil {
			return fmt.Errorf("nvx_vol_delete %s: %w", name, err)
		}
		delete(l.vols, name)
		a.Log.Info("shard deleted", "volume", v.Name, "shard", name)
	}
	return a.C.RemoveShard(ctx, v.UUID, a.Node.ID)
}

// snapshotTimeout bounds how long the owner waits for member snapshots. It is shorter
// than the data-plane barrier's auto-thaw timeout, so the owner fails and thaws before a
// late write could make the member images diverge.
const snapshotTimeout = 45 * time.Second

func snapshotHasMember(st schema.Snapshot, node string) bool {
	for _, m := range st.Members {
		if m.Node == node {
			return true
		}
	}
	return false
}

// snapshotHolder reports whether node may hold a local snapshot volume of st: a member,
// or a cleanup member (Phase 3.4).
func snapshotHolder(st schema.Snapshot, node string) bool {
	return snapshotHasMember(st, node) || slices.ContainsFunc(st.Cleanup, func(m schema.Member) bool { return m.Node == node })
}

func (a *Agent) reconcileSnapshot(ctx context.Context, l *local, st schema.Snapshot) error {
	switch st.State {
	case schema.SnapshotCreating:
		return a.reconcileSnapshotCreate(ctx, l, st)
	case schema.SnapshotFailed, schema.SnapshotDeleting:
		return a.reconcileSnapshotDelete(ctx, l, st)
	case schema.SnapshotReady:
		return a.reconcileSnapshotCleanup(ctx, l, st)
	default:
		return nil
	}
}

func (a *Agent) reconcileSnapshotCreate(ctx context.Context, l *local, st schema.Snapshot) error {
	cur, err := a.C.GetSnapshot(ctx, st.UUID)
	if err != nil {
		if errors.Is(err, cluster.ErrNotFound) {
			return nil
		}
		return err
	}
	st = cur.Snapshot
	owner := st.OwnerNode == a.Node.ID
	member := snapshotHasMember(st, a.Node.ID)
	phase := st.Phase

	if phase == "" || phase == schema.SnapshotPhaseFreezing {
		if !owner {
			return nil // wait for the owning Nexus to run the hooks, freeze writes and open the phase
		}
		v, err := a.C.GetVolume(ctx, st.SourceUUID)
		if err != nil {
			if errors.Is(err, cluster.ErrNotFound) {
				return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "source volume no longer exists")
			}
			return err
		}
		if v.State == schema.VolDeleting {
			return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "source volume is being deleted")
		}
		if v.NexusNode != a.Node.ID || v.Generation != st.Generation {
			return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "source volume Nexus changed")
		}
		if st.ApplicationConsistent {
			// Application consistency: the node plugin on the attached host must freeze
			// its mounted filesystem before the Nexus barrier stops new writes.
			rec, ok := cur.Freezes[st.HostNode]
			if ok && rec.Error != "" {
				return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "fsfreeze: "+rec.Error)
			}
			if !ok || !rec.Frozen {
				if time.Since(st.Created) > snapshotTimeout {
					return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false,
						"timed out waiting for fsfreeze on "+st.HostNode)
				}
				return nil
			}
		}
		ri, err := a.rvol(l, v.Name)
		if err != nil {
			return err
		}
		if ri == nil || ri.Fenced || !ri.Etcd || ri.Generation != v.Generation {
			return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "source volume Nexus is not running")
		}
		if err := l.dp.Call("nvx_rvol_freeze", map[string]any{"name": v.Name, "timeout_ms": 60000}, nil); err != nil {
			return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "freeze writes: "+err.Error())
		}
		// Phase 3.4: the image is what the Nexus had in sync once no write could start any
		// more, not what etcd said when the snapshot was requested: a member ejected or a
		// copy finished in between would otherwise be trusted wrongly, or left out.
		fri, err := a.rvol(l, v.Name)
		if err != nil || fri == nil || !fri.Frozen {
			_ = l.dp.Call("nvx_rvol_thaw", map[string]any{"name": v.Name}, nil)
			if err == nil {
				err = fmt.Errorf("the Nexus is not frozen after nvx_rvol_freeze")
			}
			return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "read in-sync sets at the barrier: "+err.Error())
		}
		sets := make([][]uint32, len(fri.PGs))
		for pg, ms := range fri.PGs {
			for _, m := range ms {
				if m.State == "in_sync" {
					sets[pg] = append(sets[pg], m.ID)
				}
			}
		}
		nst, err := a.C.BeginSnapshotPhase(ctx, st.UUID, a.Node.ID, st.Generation, sets, v.Members)
		if err != nil {
			_ = l.dp.Call("nvx_rvol_thaw", map[string]any{"name": v.Name}, nil)
			return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "record the barrier layout: "+err.Error())
		}
		st, phase = nst, nst.Phase
		member = snapshotHasMember(st, a.Node.ID)
		a.Log.Info("snapshot write barrier active", "snapshot", st.Name, "volume", v.Name,
			"application_consistent", st.ApplicationConsistent, "members", len(st.Members), "pg_in_sync", st.PGInSync)
	} else if owner {
		// Re-check the barrier on the owning node; if it was lost (Nexus restarted,
		// timed out), the snapshot cannot be trusted.
		v, err := a.C.GetVolume(ctx, st.SourceUUID)
		if err != nil {
			if errors.Is(err, cluster.ErrNotFound) {
				return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "source volume no longer exists")
			}
			return err
		}
		ri, err := a.rvol(l, v.Name)
		if err != nil {
			return err
		}
		if ri == nil || !ri.Frozen || ri.Fenced || !ri.Etcd || ri.Generation != st.Generation || v.Generation != st.Generation {
			return a.C.FinishSnapshot(ctx, st.UUID, a.Node.ID, false, "snapshot write barrier was lost")
		}
	}

	// Once the barrier is active, every member takes its local read-only shard snapshot.
	if phase == schema.SnapshotPhaseSnapshotting && member {
		rec, done := cur.Nodes[a.Node.ID]
		if !done || (!rec.Done && rec.Error == "") {
			if time.Since(st.Created) > snapshotTimeout {
				if err := a.C.PutSnapshotNode(ctx, st.UUID, a.Node.ID,
					schema.SnapshotNode{Error: "snapshot timed out"}); err != nil {
					return err
				}
			} else if err := a.snapshotLocalShard(ctx, l, st); err != nil {
				_ = a.C.PutSnapshotNode(ctx, st.UUID, a.Node.ID, schema.SnapshotNode{Error: err.Error()})
			} else {
				if err := a.C.PutSnapshotNode(ctx, st.UUID, a.Node.ID,
					schema.SnapshotNode{Done: true}); err != nil {
					return err
				}
			}
		}
	}

	if !owner {
		return nil
	}
	// Re-read node results after this node's contribution.
	cur, err = a.C.GetSnapshot(ctx, st.UUID)
	if err != nil {
		return err
	}
	st = cur.Snapshot
	if st.State != schema.SnapshotCreating {
		return nil
	}
	// Phase 3.4: wait until every member answered (done or error) or its node is down,
	// or the timeout; then the snapshot keeps the members that are done, as long as every
	// PG keeps an in-sync copy (cluster.CompleteSnapshot). The results are read before
	// the barrier is lifted: a member that finishes later is not part of the image.
	up := map[string]bool{}
	if nodes, err := a.C.ListNodes(ctx); err == nil {
		for _, n := range nodes {
			up[n.ID] = n.Up
		}
	} else {
		return err
	}
	var done, failed []string
	waiting := 0
	for _, m := range st.Members {
		n, ok := cur.Nodes[m.Node]
		switch {
		case ok && n.Done:
			done = append(done, m.Node)
		case ok && n.Error != "":
			failed = append(failed, m.Node+": "+n.Error)
		case !up[m.Node]:
			failed = append(failed, m.Node+": node down")
		default:
			waiting++
		}
	}
	if waiting > 0 && time.Since(st.Created) <= snapshotTimeout {
		return nil
	}
	v, err := a.C.GetVolume(ctx, st.SourceUUID)
	if err == nil {
		_ = l.dp.Call("nvx_rvol_thaw", map[string]any{"name": v.Name}, nil)
	} else if !errors.Is(err, cluster.ErrNotFound) {
		return err
	}
	if waiting > 0 {
		failed = append(failed, fmt.Sprintf("%d member(s) timed out", waiting))
	}
	res, err := a.C.CompleteSnapshot(ctx, st.UUID, a.Node.ID, done)
	if err != nil {
		return err
	}
	switch {
	case res.State == schema.SnapshotReady && len(failed) == 0:
		a.Log.Info("snapshot ready", "snapshot", st.Name, "volume", st.SourceUUID, "members", len(res.Members))
	case res.State == schema.SnapshotReady:
		a.Log.Warn("snapshot ready with fewer copies", "snapshot", st.Name, "volume", st.SourceUUID,
			"members", len(res.Members), "failed", failed)
	default:
		a.Log.Warn("snapshot failed", "snapshot", st.Name, "volume", st.SourceUUID, "err", res.Error, "members_failed", failed)
	}
	return nil
}

// reconcileSnapshotCleanup deletes this node's local snapshot of a ready snapshot it is
// not part of (Phase 3.4: its local snapshot failed or came after the barrier).
func (a *Agent) reconcileSnapshotCleanup(ctx context.Context, l *local, st schema.Snapshot) error {
	if !slices.ContainsFunc(st.Cleanup, func(m schema.Member) bool { return m.Node == a.Node.ID }) ||
		snapshotHasMember(schema.Snapshot{Members: st.Members}, a.Node.ID) {
		return nil
	}
	snapName := schema.SnapshotVolumeName(st.UUID)
	if l.hasVol(snapName) {
		if err := l.dp.Call("nvx_vol_delete", map[string]any{"name": snapName}, nil); err != nil {
			return fmt.Errorf("nvx_vol_delete %s: %w", snapName, err)
		}
		delete(l.vols, snapName)
		a.Log.Info("local shard snapshot outside the image deleted", "snapshot", st.Name, "snapshot_volume", snapName)
	}
	if err := a.C.PutSnapshotNode(ctx, st.UUID, a.Node.ID, schema.SnapshotNode{Deleted: true}); err != nil {
		return err
	}
	return a.C.FinishSnapshotCleanup(ctx, st.UUID)
}

func (a *Agent) snapshotLocalShard(ctx context.Context, l *local, st schema.Snapshot) error {
	srcName, snapName := ShardName(st.SourceUUID), schema.SnapshotVolumeName(st.UUID)
	if cur, ok := l.vols[snapName]; ok && cur.Snapshot {
		return nil
	}
	src, ok := l.vols[srcName]
	if !ok {
		return fmt.Errorf("local shard %s is missing", srcName)
	}
	if err := l.dp.Call("nvx_vol_snapshot", map[string]any{"volume": srcName, "name": snapName}, nil); err != nil {
		return fmt.Errorf("nvx_vol_snapshot %s: %w", srcName, err)
	}
	l.vols[snapName] = dataplane.Volume{Name: snapName, SizeMB: src.SizeMB, Snapshot: true}
	a.Log.Info("local shard snapshot created", "snapshot", st.Name, "volume", st.SourceUUID, "snapshot_volume", snapName)
	return nil
}

func (a *Agent) reconcileSnapshotDelete(ctx context.Context, l *local, st schema.Snapshot) error {
	cur, err := a.C.GetSnapshot(ctx, st.UUID)
	if err != nil {
		if errors.Is(err, cluster.ErrNotFound) {
			return nil
		}
		return err
	}
	st = cur.Snapshot
	if st.State == schema.SnapshotFailed && st.OwnerNode == a.Node.ID {
		if v, err := a.C.GetVolume(ctx, st.SourceUUID); err == nil {
			if ri, err := a.rvol(l, v.Name); err == nil && ri != nil && ri.Frozen {
				_ = l.dp.Call("nvx_rvol_thaw", map[string]any{"name": v.Name}, nil)
			}
		} else if !errors.Is(err, cluster.ErrNotFound) {
			return err
		}
	}
	if !snapshotHolder(st, a.Node.ID) {
		return nil
	}
	rec, ok := cur.Nodes[a.Node.ID]
	if ok && rec.Deleted {
		return a.C.FinishSnapshotDelete(ctx, st.UUID)
	}
	snapName := schema.SnapshotVolumeName(st.UUID)
	if l.hasVol(snapName) {
		if err := l.dp.Call("nvx_vol_delete", map[string]any{"name": snapName}, nil); err != nil {
			return fmt.Errorf("nvx_vol_delete %s: %w", snapName, err)
		}
		delete(l.vols, snapName)
		a.Log.Info("local shard snapshot deleted", "snapshot", st.Name, "snapshot_volume", snapName)
	}
	if err := a.C.PutSnapshotNode(ctx, st.UUID, a.Node.ID, schema.SnapshotNode{Deleted: true}); err != nil {
		return err
	}
	return a.C.FinishSnapshotDelete(ctx, st.UUID)
}

// rvolInfo is the part of nvx_rvol_info the agent uses.
type rvolMemberInfo struct {
	ID      uint32       `json:"id"`
	State   string       `json:"state"`
	Rebuild *rvolRebuild `json:"rebuild,omitempty"`
}

// rvolRebuild is a rebuilding member's progress (Phase 3.2).
type rvolRebuild struct {
	Running      bool   `json:"running"`
	TotalGrains  uint64 `json:"total_grains"`
	LeftGrains   uint64 `json:"left_grains"`
	WrittenBytes uint64 `json:"written_bytes"`
	BytesPerSec  uint64 `json:"bytes_per_sec"`
	ElapsedMS    uint64 `json:"elapsed_ms"`
}

type rvolInfo struct {
	Fenced     bool               `json:"fenced"`
	Frozen     bool               `json:"frozen"`
	Generation uint64             `json:"generation"`
	Etcd       bool               `json:"etcd"`
	Encrypted  bool               `json:"encrypted"`
	KeyID      string             `json:"key_id"`
	PGs        [][]rvolMemberInfo `json:"pgs"`
}

func (a *Agent) rvol(l *local, name string) (*rvolInfo, error) {
	var ri rvolInfo
	err := l.dp.Call("nvx_rvol_info", map[string]any{"name": name}, &ri)
	var re *dataplane.RPCError
	if errors.As(err, &re) && re.Code == -2 { // -ENOENT: no such replicated volume
		return nil, nil
	}
	if err != nil {
		// Never read another error as "not running": a claim would fence a live Nexus.
		return nil, fmt.Errorf("nvx_rvol_info: %w", err)
	}
	return &ri, nil
}

func (a *Agent) stopNexus(l *local, v schema.Volume) error {
	if v.NFS != nil {
		// The gateway uses the Nexus: tear it down first (3.5).
		if err := a.stopGateway(l, v); err != nil {
			return fmt.Errorf("nfs gateway: %w", err)
		}
	}
	if err := a.unexport(l, a.VolumeNQN(v.Name)); err != nil {
		return err
	}
	ri, err := a.rvol(l, v.Name)
	if err != nil || ri == nil {
		return err
	}
	if err := l.dp.Call("nvx_rvol_delete", map[string]any{"name": v.Name}, nil); err != nil {
		return fmt.Errorf("nvx_rvol_delete: %w", err)
	}
	a.Log.Info("nexus stopped", "volume", v.Name, "generation", ri.Generation)
	return nil
}

func (a *Agent) ensureNexus(ctx context.Context, l *local, v schema.Volume) error {
	ri, err := a.rvol(l, v.Name)
	if err != nil {
		return err
	}
	s, err := a.C.GetVolume(ctx, v.UUID)
	if err != nil {
		return err
	}
	nodes, err := a.C.ListNodes(ctx)
	if err != nil {
		return err
	}
	if ri != nil {
		keyMatches := !v.Encrypted || (ri.Encrypted && ri.KeyID == v.LineageID)
		if !ri.Fenced && ri.Etcd && ri.Generation == v.Generation && ri.Encrypted == v.Encrypted && keyMatches {
			// Started, but the first-start mark may have failed: record it before clients
			// can write, or a restart would write fresh metadata over the volume.
			if !v.Initialized {
				if err := a.C.MarkInitialized(ctx, v.UUID, v.Generation); err != nil {
					return fmt.Errorf("mark initialized: %w", err)
				}
				v.Initialized = true
			}
			if err := a.reconcileQoS(ctx, l, v, v.Generation); err != nil {
				return err
			}
			if err := a.syncNexus(ctx, l, v, &s, nodes, ri); err != nil {
				return err
			}
			if err := a.publishRebuilds(ctx, v, &s, ri); err != nil {
				a.Log.Warn("publish rebuild progress", "volume", v.Name, "err", err)
			}
			if v.NFS != nil {
				// A shared volume is never exported as a block device: its file system is
				// mounted by the gateway, and a second writer would corrupt it.
				if err := a.unexport(l, a.VolumeNQN(v.Name)); err != nil {
					return err
				}
				return a.ensureGateway(ctx, l, v)
			}
			if err := a.exportVolume(l, v); err != nil {
				return err
			}
			return a.reconcileExpansion(ctx, l, v, &s)
		}
		// Fenced (etcd refused or unreachable), an instance of another generation, or one
		// with the wrong encryption state: the next claim fences that one for good; start again.
		a.Log.Warn("nexus restart", "volume", v.Name, "fenced", ri.Fenced, "running_generation", ri.Generation,
			"etcd_generation", v.Generation, "encrypted", ri.Encrypted, "want_encrypted", v.Encrypted)
		if err := a.stopNexus(l, v); err != nil {
			return err
		}
	}
	addr := map[string]string{}
	for _, n := range nodes {
		addr[n.ID] = n.Addr
	}
	ready := map[uint32]bool{}
	for _, sh := range s.Shards {
		ready[sh.ID] = sh.Ready
	}
	used := map[uint32]bool{}
	for pg := range s.PGs {
		p := &s.PGs[pg]
		for _, id := range s.PGMembers(&s.PGs[pg]) {
			used[id] = true
		}
		for _, id := range p.InSync {
			used[id] = true
		}
		for _, pm := range p.Pending {
			used[pm.ID] = true
		}
	}
	var members []map[string]any
	for _, m := range s.Members {
		if !used[m.ID] {
			continue
		}
		if !s.Initialized && !ready[m.ID] {
			return nil // a new volume starts with every shard: wait
		}
		if m.Node == a.Node.ID {
			if !l.hasVol(ShardName(v.UUID)) {
				return nil
			}
			prTrid, err := Trid(a.Node.Addr, a.ShardNQN(v.UUID))
			if err != nil {
				return err
			}
			members = append(members, map[string]any{"id": m.ID, "shard": ShardName(v.UUID), "pr_trid": prTrid})
			continue
		}
		trid, err := Trid(addr[m.Node], a.ShardNQN(v.UUID))
		if err != nil {
			return fmt.Errorf("member %d on %s: %w", m.ID, m.Node, err)
		}
		members = append(members, map[string]any{"id": m.ID, "trid": trid})
	}
	if v.NFS != nil {
		if wait, err := a.awaitHandoff(ctx, v, nodes); err != nil || wait {
			return err
		}
	}
	cv, err := a.C.ClaimNexus(ctx, v.UUID, a.Node.ID)
	if err != nil {
		return fmt.Errorf("claim: %w", err)
	}
	var nexusDEK []byte
	if cv.Encrypted {
		if cv.NexusNode != a.Node.ID {
			return fmt.Errorf("volume %s: nexus node is %q, not %q", cv.Name, cv.NexusNode, a.Node.ID)
		}
		if cv.LineageID == "" {
			return fmt.Errorf("volume %s is encrypted without a lineage id", cv.Name)
		}
		if a.Keys == nil {
			return fmt.Errorf("volume %s is encrypted but no KEK provider is configured", cv.Name)
		}
		rec, err := a.C.GetKeyRecord(ctx, cv.LineageID)
		if err != nil {
			return fmt.Errorf("encryption key: %w", err)
		}
		nexusDEK, err = a.Keys.Unwrap(rec.WrappedDEK, rec.KEKID, rec.LineageID)
		if err != nil {
			return fmt.Errorf("unwrap volume %s key: %w", cv.Name, err)
		}
		if len(nexusDEK) != keys.DEKSize {
			keys.ZeroBytes(nexusDEK)
			return fmt.Errorf("volume %s key is %d bytes, want %d", cv.Name, len(nexusDEK), keys.DEKSize)
		}
		defer keys.ZeroBytes(nexusDEK)
	}
	qos := cv.QoS()
	if qos != (schema.QoS{}) {
		ttl, renew := a.qosLeaseParams()
		if _, err := a.C.EnsureQoSLease(ctx, v.UUID, a.Node.ID, cv.Generation, qos, ttl, renew); err != nil {
			return fmt.Errorf("qos lease: %w", err)
		}
	}
	params := map[string]any{"name": v.Name, "size_mb": v.SizeBytes >> 20, "uuid": v.UUID, "members": members,
		"commit_socket": a.CommitSock, "generation": cv.Generation,
		"rebuild_qos_mbps": a.RebuildQoSMbps, "rebuild_parallel": a.RebuildParallel,
		"max_iops": qos.MaxIOPS, "max_bytes_per_sec": qos.MaxBytesPerSec, "burst_iops": qos.BurstIOPS}
	if cv.Encrypted {
		params["encrypted"] = true
		params["dek"] = hex.EncodeToString(nexusDEK)
		params["key_id"] = cv.LineageID
	}
	// A member moved off a PG (Phase 3.3) stays in its in-sync set until this Nexus
	// retires it: start it as a member too, so in_sync is a subset of pg_members, and let
	// syncNexus retire it once the Nexus runs.
	pgMembers := make([][]uint32, len(s.PGs))
	for pg := range s.PGs {
		pgMembers[pg] = slices.Clone(s.PGMembers(&s.PGs[pg]))
		if cv.Initialized {
			for _, id := range s.PGs[pg].InSync {
				if !slices.Contains(pgMembers[pg], id) {
					pgMembers[pg] = append(pgMembers[pg], id)
				}
			}
		}
	}
	params["pg_members"] = pgMembers
	if v.LayoutUUID != "" {
		params["layout_uuid"] = v.LayoutUUID
	}
	params["pg_count"] = len(s.PGs)
	if cv.Initialized {
		sets := make([][]uint32, len(s.PGs))
		for pg, p := range s.PGs {
			sets[pg] = slices.Clone(p.InSync)
		}
		params["in_sync"] = sets
	}
	if err := l.dp.Call("nvx_rvol_create", params, nil); err != nil {
		return fmt.Errorf("nvx_rvol_create (generation %d): %w", cv.Generation, err)
	}
	a.qosAppliedSet(v.UUID, qos)
	a.Log.Info("nexus started", "volume", v.Name, "generation", cv.Generation, "members", len(members),
		"restart", cv.Initialized)
	if !cv.Initialized {
		if err := a.C.MarkInitialized(ctx, v.UUID, cv.Generation); err != nil {
			return fmt.Errorf("mark initialized: %w", err)
		}
	}
	if err := a.exportVolume(l, v); err != nil {
		return err
	}
	return a.reconcileExpansion(ctx, l, v, &s)
}

// reconcileExpansion grows a running Nexus after every in-sync member's shard has been
// grown to the new target size. Shard agents publish Shard.SizeBytes; the Nexus side
// applies the growth once and records AppliedSizeBytes in etcd.
func (a *Agent) reconcileExpansion(ctx context.Context, l *local, v schema.Volume, s *cluster.VolumeState) error {
	if v.AppliedSizeBytes == 0 || v.AppliedSizeBytes >= v.SizeBytes {
		return nil
	}
	sizeByNode := map[string]uint64{}
	for _, sh := range s.Shards {
		sizeByNode[sh.Node] = sh.SizeBytes
	}
	for pg := range s.PGs {
		for _, id := range s.PGs[pg].InSync {
			node := s.MemberNode(id)
			if node == "" || sizeByNode[node] < v.SizeBytes {
				return nil // wait for that member's shard agent
			}
		}
	}
	// The PG count is explicit: a striped volume keeps its count as it grows (see
	// cluster.ExpandVolume), and the data plane must not derive one from the size.
	if err := l.dp.Call("nvx_rvol_grow", map[string]any{"name": v.Name, "size_mb": v.SizeBytes >> 20,
		"pg_count": v.PGCount}, nil); err != nil {
		return fmt.Errorf("nvx_rvol_grow: %w", err)
	}
	if err := a.C.MarkExpanded(ctx, v.UUID, v.SizeBytes); err != nil {
		return fmt.Errorf("mark expanded: %w", err)
	}
	a.Log.Info("volume expanded", "volume", v.Name, "size_bytes", v.SizeBytes)
	return nil
}

// syncNexus applies node DOWN ejections and etcd membership changes to a running Nexus.
func (a *Agent) syncNexus(ctx context.Context, l *local, v schema.Volume, s *cluster.VolumeState,
	nodes []cluster.NodeStatus, ri *rvolInfo) error {
	up := map[string]bool{}
	addr := map[string]string{}
	for _, n := range nodes {
		up[n.ID] = n.Up
		addr[n.ID] = n.Addr
	}
	// A failed node is ejected from every PG's in-sync set as soon as it is DOWN, even
	// before any I/O notices (the grace period only delays moving the member).
	for pg := range s.PGs {
		if pg >= len(ri.PGs) {
			continue
		}
		for _, id := range s.PGs[pg].InSync {
			n := s.MemberNode(id)
			if n == "" || up[n] {
				continue
			}
			err := l.dp.Call("nvx_rvol_eject_member", map[string]any{"name": v.Name, "pg": pg, "id": id}, nil)
			if err != nil && !isNoEnt(err) {
				a.Log.Warn("eject down member", "volume", v.Name, "pg", pg, "member", id, "err", err)
			}
		}
	}
	for pg := range s.PGs {
		if pg >= len(ri.PGs) {
			continue
		}
		have := map[uint32]string{}
		for _, m := range ri.PGs[pg] {
			have[m.ID] = m.State
		}
		desired := s.PGMembers(&s.PGs[pg])
		for _, id := range desired {
			if _, ok := have[id]; ok {
				continue
			}
			params, wait, err := a.addMemberParams(l, v, s, id, up, addr)
			if err != nil {
				return err
			}
			if wait {
				return nil // target shard not ready yet
			}
			params["pg"] = pg
			if err := l.dp.Call("nvx_rvol_add_member", params, nil); err != nil && !isNoEnt(err) {
				return fmt.Errorf("add member %d to PG %d: %w", id, pg, err)
			}
		}
		for id, state := range have {
			if slices.Contains(desired, id) {
				continue
			}
			if state == "out" {
				err := l.dp.Call("nvx_rvol_remove_member", map[string]any{"name": v.Name, "pg": pg, "id": id}, nil)
				if err != nil && !isNoEnt(err) {
					a.Log.Warn("remove retired member", "volume", v.Name, "pg", pg, "member", id, "err", err)
				}
				continue
			}
			// Phase 3.3: a member moved off this PG (its new copy is in sync), trimmed, or a
			// cancelled move's copy. The data plane ejects and removes it in one step, and
			// only while at least R other members stay in sync (-EBUSY: retried later).
			err := l.dp.Call("nvx_rvol_retire_member", map[string]any{"name": v.Name, "pg": pg, "id": id,
				"keep": v.Replicas}, nil)
			var re *dataplane.RPCError
			switch {
			case err == nil:
				a.Log.Info("member retired from PG", "volume", v.Name, "pg", pg, "member", id, "state", state)
			case errors.As(err, &re) && re.Code == -16: // -EBUSY: too few others in sync now
			case !isNoEnt(err):
				a.Log.Warn("retire moved member", "volume", v.Name, "pg", pg, "member", id, "err", err)
			}
		}
	}
	return nil
}

func isNoEnt(err error) bool {
	var re *dataplane.RPCError
	return errors.As(err, &re) && re.Code == -2
}

func (a *Agent) addMemberParams(l *local, v schema.Volume, s *cluster.VolumeState, id uint32,
	up map[string]bool, addr map[string]string) (map[string]any, bool, error) {
	var m schema.Member
	for _, x := range s.Members {
		if x.ID == id {
			m = x
			break
		}
	}
	if m.ID == 0 || m.Node == "" || !up[m.Node] {
		return nil, true, nil
	}
	var sh schema.Shard
	for _, x := range s.Shards {
		if x.Node == m.Node {
			sh = x
			break
		}
	}
	if !sh.Ready || sh.ID != id {
		return nil, true, nil
	}
	if m.Node == a.Node.ID {
		if !l.hasVol(ShardName(v.UUID)) {
			return nil, true, nil
		}
		prTrid, err := Trid(a.Node.Addr, a.ShardNQN(v.UUID))
		if err != nil {
			return nil, false, err
		}
		return map[string]any{"name": v.Name,
			"member": map[string]any{"id": id, "shard": ShardName(v.UUID), "pr_trid": prTrid}}, false, nil
	}
	trid := sh.Trid
	if trid == "" {
		var err error
		trid, err = Trid(addr[m.Node], a.ShardNQN(v.UUID))
		if err != nil {
			return nil, false, err
		}
	}
	return map[string]any{"name": v.Name,
		"member": map[string]any{"id": id, "trid": trid}}, false, nil
}

// grainBytes is the Nexus rebuild unit (NVX_NEXUS_GRAIN_BLOCKS x 4 KiB).
const grainBytes = 64 << 10

// rebuildPublishEvery throttles rebuild progress writes per volume.
const rebuildPublishEvery = 2 * time.Second

// publishRebuilds writes the Nexus's rebuild progress to etcd (Phase 3.2): one record per
// rebuilding PG member, at most every rebuildPublishEvery, and at once when the last
// rebuild of the volume finished, so its records go away.
func (a *Agent) publishRebuilds(ctx context.Context, v schema.Volume, s *cluster.VolumeState, ri *rvolInfo) error {
	var recs []schema.Rebuild
	now := time.Now().UTC()
	for pg, ms := range ri.PGs {
		for _, m := range ms {
			if m.State != "rebuilding" || m.Rebuild == nil {
				continue
			}
			r := m.Rebuild
			recs = append(recs, schema.Rebuild{
				Volume: v.Name, UUID: v.UUID, PG: uint32(pg), Member: m.ID, Node: s.MemberNode(m.ID),
				NexusNode: a.Node.ID, Running: r.Running, TotalBytes: r.TotalGrains * grainBytes,
				LeftBytes: r.LeftGrains * grainBytes, WrittenBytes: r.WrittenBytes, BytesPerSec: r.BytesPerSec,
				ElapsedMS: r.ElapsedMS, Updated: now.Truncate(time.Second),
			})
		}
	}
	last, seen := a.rbPublished[v.UUID]
	if len(recs) == 0 && (!seen || last.count == 0) {
		return nil
	}
	if len(recs) > 0 && seen && now.Sub(last.at) < rebuildPublishEvery {
		return nil
	}
	if err := a.C.SyncRebuilds(ctx, v.UUID, recs); err != nil {
		return err
	}
	if a.rbPublished == nil {
		a.rbPublished = map[string]rbPublish{}
	}
	a.rbPublished[v.UUID] = rbPublish{at: now, count: len(recs)}
	return nil
}
