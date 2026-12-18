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

	DownOutInterval time.Duration // M6 grace before replacing a DOWN node (default 10 min)
	RebuildInbound  int           // per-node inbound PG rebuild limit (default 4)
	RebuildOutbound int           // per-node outbound PG rebuild limit (default 4)
	RebuildQoSMbps  uint32        // node rebuild bandwidth cap in MB/s (0 = unlimited)
	NoAutoFailover  bool          // tests/manual failover: do not move a downed Nexus automatically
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
		if err := a.reconcileFailures(ctx); err != nil {
			a.Log.Warn("node failure reconcile", "err", err)
		}
		if err := a.Reconcile(ctx); err != nil {
			a.Log.Warn("reconcile", "err", err)
		}
	}
}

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

// local is the data plane's state, read once per pass.
type local struct {
	dp    *dataplane.Client
	vols  map[string]bool // nvx_vol names
	subs  map[string]bool // exported NQNs
	tcpOK bool
}

// Reconcile runs one pass over every volume this node takes part in.
func (a *Agent) Reconcile(ctx context.Context) error {
	vols, err := a.C.ListVolumes(ctx)
	if err != nil {
		return err
	}
	// Every volume: one whose Nexus moved away may still run here and must be stopped.
	mine := vols
	if len(mine) == 0 {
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
	var errs []error
	for _, v := range mine {
		if err := a.reconcileVolume(ctx, l, v); err != nil {
			errs = append(errs, fmt.Errorf("volume %s: %w", v.Name, err))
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
	l := &local{dp: dp, vols: map[string]bool{}, subs: map[string]bool{}}
	var vols []dataplane.Volume
	if err := dp.Call("nvx_vol_list", nil, &vols); err != nil {
		return nil, fmt.Errorf("nvx_vol_list (is the pool open?): %w", err)
	}
	for _, v := range vols {
		l.vols[v.Name] = true
	}
	var subs []struct {
		NQN string `json:"nqn"`
	}
	if err := dp.Call("nvmf_get_subsystems", nil, &subs); err != nil {
		return nil, err
	}
	for _, s := range subs {
		l.subs[s.NQN] = true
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
	return l, nil
}

func (a *Agent) reconcileVolume(ctx context.Context, l *local, v schema.Volume) error {
	id := memberID(&v, a.Node.ID)
	if v.State == schema.VolDeleting {
		var errs []error
		if v.NexusNode == a.Node.ID {
			errs = append(errs, a.stopNexus(l, v))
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
	}
	if id != 0 {
		if err := a.ensureShard(ctx, l, v, id); err != nil {
			return fmt.Errorf("shard: %w", err)
		}
	} else if l.vols[ShardName(v.UUID)] || l.subs[a.ShardNQN(v.UUID)] {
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

// export makes bdev available as subsystem nqn on this node's address.
func (a *Agent) export(l *local, nqn, bdev string) error {
	if l.subs[nqn] {
		return nil
	}
	if err := a.ensureTCP(l); err != nil {
		return err
	}
	host, port, err := net.SplitHostPort(a.Node.Addr)
	if err != nil {
		return fmt.Errorf("node address %q: %w", a.Node.Addr, err)
	}
	serial := fmt.Sprintf("NVX%013d", time.Now().UnixNano()%1e13)
	if err := l.dp.Call("nvmf_create_subsystem", map[string]any{"nqn": nqn, "allow_any_host": true,
		"serial_number": serial, "model_number": "Korslab"}, nil); err != nil {
		return fmt.Errorf("nvmf_create_subsystem: %w", err)
	}
	if err := l.dp.Call("nvmf_subsystem_add_ns", map[string]any{"nqn": nqn,
		"namespace": map[string]any{"bdev_name": bdev}}, nil); err != nil {
		_ = l.dp.Call("nvmf_delete_subsystem", map[string]any{"nqn": nqn}, nil)
		return fmt.Errorf("nvmf_subsystem_add_ns: %w", err)
	}
	if err := l.dp.Call("nvmf_subsystem_add_listener", map[string]any{"nqn": nqn,
		"listen_address": map[string]any{"trtype": "tcp", "adrfam": "ipv4", "traddr": host, "trsvcid": port}},
		nil); err != nil {
		_ = l.dp.Call("nvmf_delete_subsystem", map[string]any{"nqn": nqn}, nil)
		return fmt.Errorf("nvmf_subsystem_add_listener: %w", err)
	}
	l.subs[nqn] = true
	return nil
}

func (a *Agent) unexport(l *local, nqn string) error {
	if !l.subs[nqn] {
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
	if !l.vols[name] {
		if err := l.dp.Call("nvx_vol_create", map[string]any{"name": name,
			"size_mb": v.SizeBytes>>20 + MetaMB}, nil); err != nil {
			return fmt.Errorf("nvx_vol_create %s: %w", name, err)
		}
		l.vols[name] = true
		a.Log.Info("shard created", "volume", v.Name, "shard", name, "member", id)
	}
	nqn := a.ShardNQN(v.UUID)
	if err := a.export(l, nqn, name); err != nil {
		return err
	}
	trid, err := Trid(a.Node.Addr, nqn)
	if err != nil {
		return err
	}
	want := schema.Shard{Node: a.Node.ID, ID: id, Trid: trid, Ready: true}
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
	if l.vols[name] {
		if err := l.dp.Call("nvx_vol_delete", map[string]any{"name": name}, nil); err != nil {
			return fmt.Errorf("nvx_vol_delete %s: %w", name, err)
		}
		delete(l.vols, name)
		a.Log.Info("shard deleted", "volume", v.Name, "shard", name)
	}
	return a.C.RemoveShard(ctx, v.UUID, a.Node.ID)
}

// rvolInfo is the part of nvx_rvol_info the agent uses.
type rvolMemberInfo struct {
	ID    uint32 `json:"id"`
	State string `json:"state"`
}

type rvolInfo struct {
	Fenced     bool               `json:"fenced"`
	Generation uint64             `json:"generation"`
	Etcd       bool               `json:"etcd"`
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
		if !ri.Fenced && ri.Etcd && ri.Generation == v.Generation {
			// Started, but the first-start mark may have failed: record it before clients
			// can write, or a restart would write fresh metadata over the volume.
			if !v.Initialized {
				if err := a.C.MarkInitialized(ctx, v.UUID, v.Generation); err != nil {
					return fmt.Errorf("mark initialized: %w", err)
				}
				v.Initialized = true
			}
			if err := a.syncNexus(ctx, l, v, &s, nodes, ri); err != nil {
				return err
			}
			return a.export(l, a.VolumeNQN(v.Name), v.Name)
		}
		// Fenced (etcd refused or unreachable), or an instance of another generation:
		// the next claim fences that one for good; start again.
		a.Log.Warn("nexus restart", "volume", v.Name, "fenced", ri.Fenced, "running_generation", ri.Generation,
			"etcd_generation", v.Generation)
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
			if !l.vols[ShardName(v.UUID)] {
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
	cv, err := a.C.ClaimNexus(ctx, v.UUID, a.Node.ID)
	if err != nil {
		return fmt.Errorf("claim: %w", err)
	}
	params := map[string]any{"name": v.Name, "size_mb": v.SizeBytes >> 20, "uuid": v.UUID, "members": members,
		"commit_socket": a.CommitSock, "generation": cv.Generation,
		"rebuild_qos_mbps": a.RebuildQoSMbps}
	pgMembers := make([][]uint32, len(s.PGs))
	for pg := range s.PGs {
		pgMembers[pg] = slices.Clone(s.PGMembers(&s.PGs[pg]))
	}
	params["pg_members"] = pgMembers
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
	a.Log.Info("nexus started", "volume", v.Name, "generation", cv.Generation, "members", len(members),
		"restart", cv.Initialized)
	if !cv.Initialized {
		if err := a.C.MarkInitialized(ctx, v.UUID, cv.Generation); err != nil {
			return fmt.Errorf("mark initialized: %w", err)
		}
	}
	return a.export(l, a.VolumeNQN(v.Name), v.Name)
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
			if slices.Contains(desired, id) || state != "out" {
				continue
			}
			err := l.dp.Call("nvx_rvol_remove_member", map[string]any{"name": v.Name, "pg": pg, "id": id}, nil)
			if err != nil && !isNoEnt(err) {
				a.Log.Warn("remove retired member", "volume", v.Name, "pg", pg, "member", id, "err", err)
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
		if !l.vols[ShardName(v.UUID)] {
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
