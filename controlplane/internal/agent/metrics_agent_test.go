package agent

import (
	"context"
	"io"
	"log/slog"
	"net"
	"net/http"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/metrics"
	"korslab/controlplane/internal/schema"
)

// TestMetricsScrape serves /metrics over HTTP from an agent with a volume whose Nexus
// runs on it, parses the exposition strictly and checks the data plane, Nexus, latency
// and cluster series; then a node with a lower id takes over the cluster series, and an
// agent whose data plane is gone reports korslab_dataplane_up 0.
func TestMetricsScrape(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, err := cluster.Dial([]string{startAgentEtcd(t)}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	up := func(n schema.Node) schema.Node {
		t.Helper()
		if _, err := c.RegisterNode(ctx, n); err != nil {
			t.Fatal(err)
		}
		go func() { _ = c.Heartbeat(ctx, n.ID, "test", 5*time.Second, nil) }()
		deadline := time.Now().Add(5 * time.Second)
		for {
			ns, _ := c.ListNodes(ctx)
			for _, x := range ns {
				if x.ID == n.ID && x.Up {
					return x.Node
				}
			}
			if time.Now().After(deadline) {
				t.Fatalf("%s did not become up", n.ID)
			}
			time.Sleep(20 * time.Millisecond)
		}
	}
	node := up(schema.Node{ID: "node-m", Rack: "r0", WeightTB: 1, Addr: "10.0.0.1:4420"})
	dp := startFakeDP(t)
	a := &Agent{Node: node, C: c, RPC: dp.path, CommitSock: filepath.Join(t.TempDir(), "commit.sock"),
		Log: slog.New(slog.NewTextHandler(io.Discard, nil)), Version: "v-test"}
	v, err := c.CreateVolume(ctx, cluster.CreateVolumeOpts{Name: "pvc-metrics", SizeBytes: 8 << 20, Replicas: 1})
	if err != nil {
		t.Fatal(err)
	}
	if err := a.Reconcile(ctx); err != nil {
		t.Fatal(err)
	}
	a.timeLoop(loopVolumes, time.Now().Add(-50*time.Millisecond), nil)

	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	go func() { _ = a.serveMetrics(ctx, ln) }()
	url := "http://" + ln.Addr().String() + "/metrics"
	scrape := func() *metrics.Scrape {
		t.Helper()
		resp, err := http.Get(url)
		if err != nil {
			t.Fatal(err)
		}
		defer resp.Body.Close()
		if ct := resp.Header.Get("Content-Type"); !strings.HasPrefix(ct, "text/plain; version=0.0.4") {
			t.Fatalf("content type %q", ct)
		}
		body, _ := io.ReadAll(resp.Body)
		sc, err := metrics.Parse(strings.NewReader(string(body)))
		if err != nil {
			t.Fatalf("exposition does not parse: %v\n%s", err, body)
		}
		return sc
	}
	sc := scrape()
	want := func(name string, val float64, kv ...string) {
		t.Helper()
		got, ok := sc.Get(name, kv...)
		if !ok || got != val {
			t.Errorf("%s%v = %v (present %v), want %v", name, kv, got, ok, val)
		}
	}
	n := []string{"node", "node-m"}
	nv := append(n[:2:2], "volume", "pvc-metrics", "uuid", v.UUID)
	want("korslab_agent_info", 1, "node", "node-m", "rack", "r0", "version", "v-test")
	want("korslab_agent_reconcile_passes_total", 1, append(n[:2:2], "loop", "volumes")...)
	want("korslab_agent_etcd_up", 1, n...)
	want("korslab_dataplane_up", 1, n...)
	want("korslab_pool_open", 1, n...)
	want("korslab_pool_capacity_bytes", 256*4<<20, n...)
	want("korslab_pool_used_bytes", 16*4<<20, n...)
	want("korslab_pool_journal_used_ratio", 0.25, n...)
	want("korslab_pool_writes_total", 22, n...)
	want("korslab_disk_state", 1, "node", "node-m", "disk", "0", "path", "/dev/fake", "tier", "nvme", "state", "active")
	want("korslab_disk_state", 0, "node", "node-m", "disk", "0", "path", "/dev/fake", "tier", "nvme", "state", "failed")
	want("korslab_local_volume_size_bytes", float64((8+MetaMB)<<20), "node", "node-m", "local", ShardName(v.UUID),
		"volume", "pvc-metrics", "kind", "shard")
	want("korslab_volume_member_writes_total", 30, nv...)
	want("korslab_volume_member_ejections_total", 1, nv...)
	want("korslab_volume_qos_wait_seconds_total", 1.5, nv...)
	want("korslab_volume_pg_members", float64(len(dp.rvolPGMembers(v.Name))), append(nv[:6:6], "state", "in_sync")...)
	// Latency: buckets in seconds, cumulative; 10 writes at <=250us, 5 above 5 s.
	w := append(nv[:6:6], "op", "write")
	want("korslab_volume_io_latency_seconds_bucket", 0, append(w[:8:8], "le", "0.0001")...)
	want("korslab_volume_io_latency_seconds_bucket", 10, append(w[:8:8], "le", "0.00025")...)
	want("korslab_volume_io_latency_seconds_bucket", 10, append(w[:8:8], "le", "5")...)
	want("korslab_volume_io_latency_seconds_bucket", 15, append(w[:8:8], "le", "+Inf")...)
	want("korslab_volume_io_latency_seconds_count", 15, w...)
	want("korslab_volume_io_latency_seconds_sum", 10*200e-6+5*6, w...)
	want("korslab_volume_io_bytes_total", 15*4096, w...)
	want("korslab_volume_io_errors_total", 1, w...)
	if _, ok := sc.Get("korslab_volume_io_bytes_total", append(nv[:6:6], "op", "flush")...); ok {
		t.Error("flush has no byte counter")
	}
	if sc.Types["korslab_volume_io_latency_seconds"] != metrics.Histogram {
		t.Error("latency is not a histogram")
	}
	// Cluster series: this is the only up node, so it reports them.
	want("korslab_cluster_reporter", 1, n...)
	want("korslab_cluster_node_up", 1, "node", "node-m", "rack", "r0")
	want("korslab_cluster_volumes", 1, "state", schema.VolReady)
	st, _ := c.GetVolume(ctx, v.UUID)
	want("korslab_cluster_pgs", float64(len(st.PGs)))
	want("korslab_cluster_pgs_degraded", 0)
	want("korslab_cluster_pgs_moving_limit", 1)
	want("korslab_cluster_volume_pgs_degraded", 0, "volume", "pvc-metrics", "uuid", v.UUID)

	// A node with a lower id comes up: it becomes the reporter, this agent stops.
	up(schema.Node{ID: "node-a", Rack: "r1", WeightTB: 1, Addr: "10.0.0.2:4420"})
	time.Sleep(1100 * time.Millisecond) // past the scrape cache
	sc = scrape()
	want("korslab_cluster_reporter", 0, n...)
	if _, cnt := sc.Sum("korslab_cluster_pgs"); cnt != 0 {
		t.Error("a non-reporter exports cluster series")
	}
	want("korslab_dataplane_up", 1, n...) // node series stay

	// No data plane: up 0 and no data plane series, still a valid exposition.
	b := &Agent{Node: node, C: c, RPC: filepath.Join(t.TempDir(), "gone.sock"), Log: a.Log}
	s := b.CollectMetrics(ctx)
	if s.Err() != nil {
		t.Fatal(s.Err())
	}
	var buf strings.Builder
	_, _ = s.WriteTo(&buf)
	sc, err = metrics.Parse(strings.NewReader(buf.String()))
	if err != nil {
		t.Fatal(err)
	}
	want("korslab_dataplane_up", 0, n...)
	if _, cnt := sc.Sum("korslab_pool_capacity_bytes"); cnt != 0 {
		t.Error("pool series without a data plane")
	}
}
