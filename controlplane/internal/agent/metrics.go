package agent

// Phase 3.10: Prometheus telemetry. ServeMetrics answers GET /metrics with a fresh Set
// built from:
//
//   - the agent itself: reconcile passes, errors and duration per loop;
//   - the data plane: pool and disk counters (nvx_pool_info), local shards (nvx_vol_list)
//     and, for every volume whose Nexus runs here, the Nexus counters, client I/O latency
//     histograms, QoS throttling, member states and rebuild progress (nvx_rvol_info);
//   - etcd, on one agent only (the lowest up node id, so a cluster-wide series is not
//     summed over agents): nodes, volumes, degraded/rebuilding/moving PGs, snapshots.
//
// Every series carries node="<id>" except the cluster-wide ones; Prometheus adds the
// instance label of the agent it scraped.

import (
	"context"
	"errors"
	"net"
	"net/http"
	"strconv"
	"sync"
	"sync/atomic"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/dataplane"
	"korslab/controlplane/internal/metrics"
	"korslab/controlplane/internal/schema"
)

const (
	extentBytes = 4 << 20 // NVX_EXTENT_BLOCKS x 4 KiB
)

// Loops the agent counts passes and errors of.
const (
	loopVolumes   = "volumes"
	loopFailures  = "failures"
	loopRebalance = "rebalance"
	loopReaper    = "snapshot_reaper"
)

var loopNames = []string{loopVolumes, loopFailures, loopRebalance, loopReaper}

// loopStats counts one reconcile loop (atomics: written by Run, read by scrapes).
type loopStats struct {
	passes, errors atomic.Uint64
	lastNanos      atomic.Int64 // duration of the last pass
	lastOK         atomic.Int64 // unix time of the last pass without error
}

type agentStats struct {
	loops    map[string]*loopStats
	initOnce sync.Once
	moves    atomic.Uint64 // rebalance moves this agent started
}

func (s *agentStats) loop(name string) *loopStats {
	s.initOnce.Do(func() {
		s.loops = map[string]*loopStats{}
		for _, n := range loopNames {
			s.loops[n] = &loopStats{}
		}
	})
	return s.loops[name]
}

// timeLoop records one pass of a loop.
func (a *Agent) timeLoop(name string, start time.Time, err error) {
	l := a.stats.loop(name)
	l.passes.Add(1)
	l.lastNanos.Store(int64(time.Since(start)))
	if err != nil {
		l.errors.Add(1)
	} else {
		l.lastOK.Store(time.Now().Unix())
	}
}

// ServeMetrics serves /metrics and /healthz on addr until ctx ends.
func (a *Agent) ServeMetrics(ctx context.Context, addr string) error {
	ln, err := net.Listen("tcp", addr)
	if err != nil {
		return err
	}
	return a.serveMetrics(ctx, ln)
}

func (a *Agent) serveMetrics(ctx context.Context, ln net.Listener) error {
	var (
		mu     sync.Mutex
		cached []byte
		at     time.Time
	)
	mux := http.NewServeMux()
	mux.HandleFunc("/metrics", func(w http.ResponseWriter, r *http.Request) {
		// Concurrent scrapes share one collection; a second scrape within a second reuses
		// it, so many Prometheus servers do not multiply data plane RPCs.
		mu.Lock()
		if cached == nil || time.Since(at) > time.Second {
			cctx, cancel := context.WithTimeout(r.Context(), 15*time.Second)
			s := a.CollectMetrics(cctx)
			cancel()
			if err := s.Err(); err != nil {
				a.Log.Warn("metrics", "err", err)
			}
			var b bytesBuffer
			_, _ = s.WriteTo(&b)
			cached, at = b.b, time.Now()
		}
		body := cached
		mu.Unlock()
		w.Header().Set("Content-Type", metrics.ContentType)
		_, _ = w.Write(body)
	})
	mux.HandleFunc("/healthz", func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write([]byte("ok\n"))
	})
	srv := &http.Server{Handler: mux, ReadHeaderTimeout: 10 * time.Second}
	go func() {
		<-ctx.Done()
		sctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		_ = srv.Shutdown(sctx)
		cancel()
	}()
	a.Log.Info("metrics on", "addr", ln.Addr().String())
	if err := srv.Serve(ln); err != nil && !errors.Is(err, http.ErrServerClosed) {
		return err
	}
	return nil
}

type bytesBuffer struct{ b []byte }

func (b *bytesBuffer) Write(p []byte) (int, error) { b.b = append(b.b, p...); return len(p), nil }

// CollectMetrics builds one scrape. It never fails: a source that cannot be read gives
// its *_up gauge 0 and its series are left out.
func (a *Agent) CollectMetrics(ctx context.Context) *metrics.Set {
	s := metrics.NewSet()
	node := a.Node.ID
	s.Gauge("korslab_agent_info", "Agent build and node identity (always 1).", 1,
		"node", node, "rack", a.Node.Rack, "version", a.Version)
	for _, n := range loopNames {
		l := a.stats.loop(n)
		s.Counter("korslab_agent_reconcile_passes_total", "Reconcile passes per agent loop.",
			float64(l.passes.Load()), "node", node, "loop", n)
		s.Counter("korslab_agent_reconcile_errors_total", "Reconcile passes that ended in an error.",
			float64(l.errors.Load()), "node", node, "loop", n)
		s.Gauge("korslab_agent_reconcile_duration_seconds", "Duration of the last reconcile pass.",
			time.Duration(l.lastNanos.Load()).Seconds(), "node", node, "loop", n)
		if ok := l.lastOK.Load(); ok > 0 {
			s.Gauge("korslab_agent_reconcile_last_success_timestamp_seconds",
				"Unix time of the last reconcile pass without error.", float64(ok), "node", node, "loop", n)
		}
	}
	s.Counter("korslab_agent_rebalance_moves_started_total", "PG moves this agent's rebalancer started.",
		float64(a.stats.moves.Load()), "node", node)

	vols, verr := a.C.ListVolumes(ctx)
	etcdUp := 1.0
	if verr != nil {
		etcdUp = 0
		a.Log.Warn("metrics: list volumes", "err", verr)
	}
	s.Gauge("korslab_agent_etcd_up", "1 if the agent could read etcd for this scrape.", etcdUp, "node", node)
	byUUID := map[string]schema.Volume{}
	for _, v := range vols {
		byUUID[v.UUID] = v
	}
	if a.RPC != "" {
		a.collectDataPlane(s, vols, byUUID)
	}
	if verr == nil {
		a.collectCluster(ctx, s, vols)
	}
	return s
}

func (a *Agent) collectDataPlane(s *metrics.Set, vols []schema.Volume, byUUID map[string]schema.Volume) {
	node := a.Node.ID
	dp, err := dataplane.Dial(a.RPC, 5*time.Second)
	up := 1.0
	if err != nil {
		up = 0
	} else {
		defer dp.Close()
		if err := dp.Call("spdk_get_version", nil, nil); err != nil {
			up = 0
		}
	}
	s.Gauge("korslab_dataplane_up", "1 if the data plane answered JSON-RPC for this scrape.", up, "node", node)
	if up == 0 {
		return
	}

	var p dataplane.Pool
	poolOpen := 1.0
	if err := dp.Call("nvx_pool_info", nil, &p); err != nil {
		poolOpen = 0
	}
	s.Gauge("korslab_pool_open", "1 if a storage pool is open in the data plane.", poolOpen, "node", node)
	if poolOpen == 1 {
		collectPool(s, node, &p)
	}

	var local []dataplane.Volume
	if err := dp.Call("nvx_vol_list", nil, &local); err == nil {
		for _, lv := range local {
			name, uuid := lv.Name, ""
			kind := "volume"
			if lv.Snapshot {
				kind = "snapshot"
			}
			if len(lv.Name) > 2 && lv.Name[:2] == "s-" {
				uuid = lv.Name[2:]
				if v, ok := byUUID[uuid]; ok {
					name = v.Name
				}
				kind = "shard"
			}
			kv := []string{"node", node, "local", lv.Name, "volume", name, "kind", kind}
			s.Gauge("korslab_local_volume_size_bytes", "Logical size of a local data plane volume (shard, snapshot or plain).",
				float64(lv.SizeMB<<20), kv...)
			s.Gauge("korslab_local_volume_allocated_bytes", "Space a local volume holds in the pool.",
				float64(lv.AllocatedMB<<20), kv...)
		}
	}

	for _, v := range vols {
		if v.NexusNode != node || v.State == schema.VolDeleting {
			continue
		}
		var ri rvolMetrics
		if err := dp.Call("nvx_rvol_info", map[string]any{"name": v.Name}, &ri); err != nil {
			continue // not running here (yet)
		}
		collectNexus(s, node, v, &ri)
	}
}

func collectPool(s *metrics.Set, node string, p *dataplane.Pool) {
	kv := []string{"node", node}
	s.Gauge("korslab_pool_capacity_bytes", "Data capacity of the pool.", float64(p.ExtentsTotal)*extentBytes, kv...)
	s.Gauge("korslab_pool_used_bytes", "Pool space allocated to volumes.", float64(p.ExtentsUsed)*extentBytes, kv...)
	s.Gauge("korslab_pool_volumes", "Local volumes in the pool.", float64(p.Volumes), kv...)
	s.Gauge("korslab_pool_disks", "Disks in the pool.", float64(p.NDisks), kv...)
	s.Gauge("korslab_pool_disks_missing", "Pool disks not found at open.", float64(p.DisksMissing), kv...)
	s.Gauge("korslab_pool_disks_failed", "Pool disks marked failed.", float64(p.DisksFailed), kv...)
	s.Gauge("korslab_pool_journal_used_ratio", "Fraction of the metadata journal ring in use.",
		ratio(p.JournalUsedBlocks, p.JournalRingBlocks), kv...)
	s.Gauge("korslab_pool_drain_pending_extents", "Extents still to move off draining disks.", float64(p.DrainPending), kv...)
	s.Gauge("korslab_pool_flatten_pending", "Clone flattens queued.", float64(p.FlattenPending), kv...)
	for _, c := range []struct {
		name, help string
		v          uint64
	}{
		{"korslab_pool_reads_total", "Reads served by the pool.", p.Reads},
		{"korslab_pool_writes_total", "Writes to the pool.", p.Writes},
		{"korslab_pool_flushes_total", "Flushes to the pool.", p.Flushes},
		{"korslab_pool_crc_errors_total", "Metadata or data CRC mismatches found.", p.CRCErrors},
		{"korslab_pool_tier_fallbacks_total", "Allocations that fell back to another tier.", p.TierFallbacks},
		{"korslab_pool_extents_moved_total", "Extents moved between disks.", p.ExtentsMoved},
		{"korslab_pool_unmaps_total", "Unmap requests.", p.Unmaps},
		{"korslab_pool_checkpoints_total", "Metadata checkpoints written.", p.Checkpoints},
		{"korslab_pool_journal_records_total", "Metadata journal records written.", p.JournalRecords},
	} {
		s.Counter(c.name, c.help, float64(c.v), kv...)
	}
	for _, d := range p.Disks {
		dk := []string{"node", node, "disk", strconv.FormatUint(uint64(d.DiskID), 10), "path", d.Path, "tier", d.Tier}
		s.Gauge("korslab_disk_capacity_bytes", "Data capacity of a pool disk.", float64(d.ExtentsTotal)*extentBytes, dk...)
		s.Gauge("korslab_disk_used_bytes", "Allocated space on a pool disk.", float64(d.ExtentsUsed)*extentBytes, dk...)
		s.Counter("korslab_disk_read_ios_total", "Read I/Os sent to a pool disk.", float64(d.ReadIOs), dk...)
		s.Counter("korslab_disk_write_ios_total", "Write I/Os sent to a pool disk.", float64(d.WriteIOs), dk...)
		state := d.State
		if state == "" {
			state = "active"
		}
		for _, st := range []string{"active", "draining", "missing", "failed", "removed"} {
			v := 0.0
			if st == state {
				v = 1
			}
			s.Gauge("korslab_disk_state", "1 for the disk's current state.", v, append(dk[:len(dk):len(dk)], "state", st)...)
		}
	}
}

func ratio(a, b uint64) float64 {
	if b == 0 {
		return 0
	}
	return float64(a) / float64(b)
}

// rvolMetrics is the part of nvx_rvol_info the metrics use.
type rvolMetrics struct {
	Fenced     bool   `json:"fenced"`
	Frozen     bool   `json:"frozen"`
	Generation uint64 `json:"generation"`
	PGs        [][]struct {
		ID      uint32 `json:"id"`
		State   string `json:"state"`
		Rebuild *struct {
			Running     bool   `json:"running"`
			Target      string `json:"target"`
			TotalGrains uint64 `json:"total_grains"`
			LeftGrains  uint64 `json:"left_grains"`
			Written     uint64 `json:"written_bytes"`
			BytesPerSec uint64 `json:"bytes_per_sec"`
		} `json:"rebuild"`
	} `json:"pgs"`
	Stats   map[string]uint64 `json:"stats"`
	QoS     map[string]uint64 `json:"qos"`
	Latency *struct {
		BoundsUS []uint64    `json:"bounds_us"`
		Read     *rvolLatOps `json:"read"`
		Write    *rvolLatOps `json:"write"`
		Flush    *rvolLatOps `json:"flush"`
	} `json:"latency"`
}

type rvolLatOps struct {
	Counts []uint64 `json:"counts"`
	SumUS  uint64   `json:"sum_us"`
	Count  uint64   `json:"count"`
	Bytes  uint64   `json:"bytes"`
	Errors uint64   `json:"errors"`
}

// Nexus counters exported as <prefix><name>_total.
var nexusCounters = []struct{ key, name, help string }{
	{"member_writes", "member_writes", "Writes sent to individual members."},
	{"ejections", "member_ejections", "In-sync members removed after a failure."},
	{"rejoins", "member_rejoins", "Members that became in sync again."},
	{"rebuild_bytes", "rebuild_bytes", "Bytes written to rebuilding members."},
	{"rebuild_grains", "rebuild_grains", "Grains copied by rebuilds."},
	{"rebuild_failures", "rebuild_failures", "Rebuilding members that failed."},
	{"read_failovers", "read_failovers", "Reads retried on another in-sync member."},
	{"read_repairs", "read_repairs", "Failed members repaired in place from a peer copy."},
	{"read_repair_failures", "read_repair_failures", "Read repairs that failed and ejected the member."},
	{"intent_persists", "intent_persists", "Synchronous write-intent flushes before a write."},
	{"meta_failures", "meta_failures", "Members ejected after a metadata write failed."},
	{"pr_conflicts", "reservation_conflicts", "Member results showing another Nexus holds the reservation."},
}

var memberStates = []string{"in_sync", "rebuilding", "out"}

func collectNexus(s *metrics.Set, node string, v schema.Volume, ri *rvolMetrics) {
	kv := []string{"node", node, "volume", v.Name, "uuid", v.UUID}
	s.Gauge("korslab_volume_nexus_info", "1 for each volume whose Nexus runs on this node.", 1,
		append(kv[:len(kv):len(kv)], "generation", strconv.FormatUint(ri.Generation, 10))...)
	s.Gauge("korslab_volume_fenced", "1 if this Nexus was fenced by a newer one.", b2f(ri.Fenced), kv...)
	s.Gauge("korslab_volume_frozen", "1 while a snapshot write barrier is up.", b2f(ri.Frozen), kv...)
	for _, c := range nexusCounters {
		s.Counter("korslab_volume_"+c.name+"_total", c.help, float64(ri.Stats[c.key]), kv...)
	}
	s.Gauge("korslab_volume_rebuilds_running", "PG rebuild tasks copying data now.", float64(ri.Stats["rebuild_running"]), kv...)
	s.Counter("korslab_volume_qos_throttled_ops_total", "Client I/Os delayed by the QoS limit.",
		float64(ri.QoS["throttled_ops"]), kv...)
	s.Counter("korslab_volume_qos_wait_seconds_total", "Time client I/Os waited for QoS tokens.",
		float64(ri.QoS["wait_ns"])/1e9, kv...)
	s.Gauge("korslab_volume_qos_max_iops", "Configured IOPS limit (0 = none).", float64(ri.QoS["max_iops"]), kv...)
	s.Gauge("korslab_volume_qos_max_bytes_per_second", "Configured bandwidth limit (0 = none).",
		float64(ri.QoS["max_bytes_per_sec"]), kv...)

	if l := ri.Latency; l != nil {
		bounds := make([]float64, len(l.BoundsUS))
		for i, b := range l.BoundsUS {
			bounds[i] = float64(b) / 1e6
		}
		for op, o := range map[string]*rvolLatOps{"read": l.Read, "write": l.Write, "flush": l.Flush} {
			if o == nil || len(o.Counts) != len(bounds)+1 {
				continue
			}
			okv := append(kv[:len(kv):len(kv)], "op", op)
			s.Histogram("korslab_volume_io_latency_seconds", "Client I/O latency through the Nexus, submit to completion.",
				bounds, o.Counts, float64(o.SumUS)/1e6, okv...)
			s.Counter("korslab_volume_io_errors_total", "Client I/Os that failed.", float64(o.Errors), okv...)
			if op != "flush" {
				s.Counter("korslab_volume_io_bytes_total", "Client bytes read or written.", float64(o.Bytes), okv...)
			}
		}
	}

	count := map[string]int{}
	for pg, ms := range ri.PGs {
		for _, m := range ms {
			count[m.State]++
			if m.Rebuild == nil {
				continue
			}
			rk := append(kv[:len(kv):len(kv)], "pg", strconv.Itoa(pg), "member", strconv.FormatUint(uint64(m.ID), 10),
				"target", m.Rebuild.Target)
			s.Gauge("korslab_rebuild_remaining_bytes", "Data a PG rebuild still has to copy.",
				float64(m.Rebuild.LeftGrains)*grainBytes, rk...)
			s.Gauge("korslab_rebuild_total_bytes", "Data a PG rebuild copies in all.",
				float64(m.Rebuild.TotalGrains)*grainBytes, rk...)
			s.Gauge("korslab_rebuild_bytes_per_second", "Current copy rate of a PG rebuild.",
				float64(m.Rebuild.BytesPerSec), rk...)
		}
	}
	for _, st := range memberStates {
		s.Gauge("korslab_volume_pg_members", "PG member slots of this Nexus by state.", float64(count[st]),
			append(kv[:len(kv):len(kv)], "state", st)...)
	}
}

func b2f(b bool) float64 {
	if b {
		return 1
	}
	return 0
}

// collectCluster adds the cluster-wide series when this agent is the reporter: the up
// node with the lowest id. Others report korslab_cluster_reporter 0 and nothing else.
func (a *Agent) collectCluster(ctx context.Context, s *metrics.Set, vols []schema.Volume) {
	nodes, err := a.C.ListNodes(ctx)
	if err != nil {
		return
	}
	reporter := ""
	for _, n := range nodes {
		if n.Up && (reporter == "" || n.ID < reporter) {
			reporter = n.ID
		}
	}
	is := reporter == a.Node.ID
	s.Gauge("korslab_cluster_reporter", "1 on the one agent that exports the korslab_cluster_* series.", b2f(is),
		"node", a.Node.ID)
	if !is {
		return
	}
	for _, n := range nodes {
		kv := []string{"node", n.ID, "rack", n.Rack}
		s.Gauge("korslab_cluster_node_up", "1 if the node's liveness lease is held.", b2f(n.Up), kv...)
		s.Gauge("korslab_cluster_node_admin_in", "1 if the node takes placements (0: drained).", b2f(n.Admin != schema.AdminOut), kv...)
		s.Gauge("korslab_cluster_node_weight_tb", "Effective placement weight.", n.WeightTB, kv...)
	}

	var pgs, degraded, unavailable, rebuilding, moving float64
	states := map[string]float64{schema.VolCreating: 0, schema.VolReady: 0, schema.VolDeleting: 0}
	for _, v := range vols {
		states[v.State]++
		if v.State == schema.VolDeleting {
			continue
		}
		st, err := a.C.GetVolume(ctx, v.UUID)
		if err != nil {
			continue
		}
		var vd float64
		for i := range st.PGs {
			p := &st.PGs[i]
			pgs++
			switch {
			case len(p.InSync) == 0:
				unavailable++
				vd++
			case len(p.InSync) < v.Replicas:
				vd++
			}
			mv, rb := false, false
			for _, x := range p.Pending {
				mv = mv || x.Move
				rb = rb || !x.Move
			}
			if mv {
				moving++
			}
			if rb {
				rebuilding++
			}
		}
		degraded += vd
		kv := []string{"volume", v.Name, "uuid", v.UUID}
		s.Gauge("korslab_cluster_volume_size_bytes", "Provisioned size of a volume.", float64(v.SizeBytes), kv...)
		s.Gauge("korslab_cluster_volume_replicas", "Copies per PG the volume wants.", float64(v.Replicas), kv...)
		s.Gauge("korslab_cluster_volume_pgs", "PGs of a volume.", float64(len(st.PGs)), kv...)
		s.Gauge("korslab_cluster_volume_pgs_degraded", "PGs of a volume with fewer in-sync copies than wanted.", vd, kv...)
		s.Gauge("korslab_cluster_volume_attached", "1 if a host has the volume attached.", b2f(v.AttachedNode != ""), kv...)
	}
	for st, n := range states {
		s.Gauge("korslab_cluster_volumes", "Volumes by state.", n, "state", st)
	}
	s.Gauge("korslab_cluster_pgs", "PGs of all volumes not being deleted.", pgs)
	s.Gauge("korslab_cluster_pgs_degraded", "PGs with fewer in-sync copies than their volume wants.", degraded)
	s.Gauge("korslab_cluster_pgs_unavailable", "PGs with no in-sync copy.", unavailable)
	s.Gauge("korslab_cluster_pgs_rebuilding", "PGs rebuilding a replacement member.", rebuilding)
	s.Gauge("korslab_cluster_pgs_moving", "PGs with a rebalancer move in progress.", moving)
	s.Gauge("korslab_cluster_pgs_moving_limit", "PGs allowed to move at once.",
		float64(cluster.MaxMoving(int(pgs), a.RebalanceMaxMoving)))

	if snaps, err := a.C.ListSnapshots(ctx); err == nil {
		sc := map[string]float64{schema.SnapshotCreating: 0, schema.SnapshotReady: 0, schema.SnapshotFailed: 0}
		var deg float64
		for _, sn := range snaps {
			sc[sn.State]++
			if sn.Degraded {
				deg++
			}
		}
		for st, n := range sc {
			s.Gauge("korslab_cluster_snapshots", "Snapshots by state.", n, "state", st)
		}
		s.Gauge("korslab_cluster_snapshots_degraded", "Snapshots holding fewer copies of some PG than the source had.", deg)
	}
}
