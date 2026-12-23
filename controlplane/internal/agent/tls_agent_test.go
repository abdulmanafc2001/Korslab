package agent

import (
	"context"
	"io"
	"log/slog"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/schema"
)

func tlsSecret(t *testing.T, digit string) *keys.TLSSecret {
	t.Helper()
	p := filepath.Join(t.TempDir(), "secret")
	if err := os.WriteFile(p, []byte(strings.Repeat(digit, 64)), 0o600); err != nil {
		t.Fatal(err)
	}
	s, err := keys.LoadTLSSecret(p)
	if err != nil {
		t.Fatal(err)
	}
	return s
}

// One node goes from clear to TLS to another secret, while a second node stays in clear.
func TestAgentTLS(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, err := cluster.Dial([]string{startAgentEtcd(t)}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	node := schema.Node{ID: "node-0", Rack: "r0", WeightTB: 1, Addr: "10.0.0.1:4420"}
	register := func(n schema.Node) schema.Node {
		t.Helper()
		got, err := c.RegisterNode(ctx, n)
		if err != nil {
			t.Fatal(err)
		}
		return got
	}
	node = register(node)
	go func() { _ = c.Heartbeat(ctx, node.ID, "test", 5*time.Second, nil) }()
	for i := 0; ; i++ {
		if ns, _ := c.ListNodes(ctx); len(ns) == 1 && ns[0].Up {
			break
		}
		if i > 250 {
			t.Fatal("node did not become up")
		}
		time.Sleep(20 * time.Millisecond)
	}
	dp := startFakeDP(t)
	a := &Agent{Node: node, C: c, RPC: dp.path, CommitSock: filepath.Join(t.TempDir(), "commit.sock"),
		Log: slog.New(slog.NewTextHandler(io.Discard, nil))}
	reconcile := func(what string) {
		t.Helper()
		if err := a.Reconcile(ctx); err != nil {
			t.Fatalf("reconcile (%s): %v", what, err)
		}
	}
	v, err := c.CreateVolume(ctx, cluster.CreateVolumeOpts{Name: "v", SizeBytes: 8 << 20, Replicas: 1})
	if err != nil {
		t.Fatal(err)
	}
	host := schema.HostNQN("app")
	if _, err := c.AttachVolume(ctx, v.UUID, "app", host); err == nil {
		t.Fatal("attached before the volume is ready")
	}
	reconcile("clear")
	shard, vol := a.ShardNQN(v.UUID), a.VolumeNQN("v")
	if s, _ := dp.subsystem(shard); !s.AllowAnyHost || s.Secure || s.Model != plainModel {
		t.Fatalf("clear shard export: %+v", s)
	}
	// Another node, in clear, joins the cluster.
	register(schema.Node{ID: "node-1", Rack: "r1", WeightTB: 1, Addr: "10.0.0.2:4420"})

	// Connect only: this node can reach TLS nodes, but serves in clear as before.
	a.TLS = tlsSecret(t, "1")
	reconcile("connect only")
	if s, _ := dp.subsystem(shard); s.Secure || !s.AllowAnyHost {
		t.Fatalf("connect-only shard export: %+v", s)
	}
	if dp.tlsPSK == "" || len(dp.tlsAddrs) != 0 {
		t.Fatalf("connect-only config: key %q, addresses %v", dp.tlsPSK, dp.tlsAddrs)
	}

	// TLS on: every export is made again, over TLS, with a key per host.
	node.TLS = true
	a.Node = register(node)
	reconcile("tls")
	nodeHosts := []string{TLSNodeNQN("node-0"), TLSNodeNQN("node-1")}
	slices.Sort(nodeHosts)
	s, _ := dp.subsystem(shard)
	if s.AllowAnyHost || !s.Secure || !slices.Equal(s.Hosts, nodeHosts) || len(s.PSK) != 2 ||
		s.PSK[nodeHosts[0]] == s.PSK[nodeHosts[1]] {
		t.Fatalf("TLS shard export: %+v", s)
	}
	if dp.tlsPSK != s.PSK[TLSNodeNQN("node-0")] || !slices.Equal(dp.tlsAddrs, []string{"10.0.0.1:4420"}) {
		t.Fatalf("own key %q, addresses %v", dp.tlsPSK, dp.tlsAddrs)
	}
	if s, _ := dp.subsystem(vol); s.AllowAnyHost || !s.Secure || len(s.Hosts) != 0 {
		t.Fatalf("an unattached volume under TLS must be closed: %+v", s)
	}
	if _, err := c.AttachVolume(ctx, v.UUID, "app", host); err != nil {
		t.Fatal(err)
	}
	reconcile("attach")
	s, _ = dp.subsystem(vol)
	psk, _ := a.TLS.HostPSK(host)
	if s.AllowAnyHost || !slices.Equal(s.Hosts, []string{host}) || dp.tlsKeys[s.PSK[host]] != psk {
		t.Fatalf("attached volume: %+v", s)
	}

	// The other node switches: it is reached over TLS from now on, and stays allowed.
	register(schema.Node{ID: "node-1", Rack: "r1", WeightTB: 1, Addr: "10.0.0.2:4420", TLS: true})
	reconcile("second node")
	if !slices.Equal(dp.tlsAddrs, []string{"10.0.0.1:4420", "10.0.0.2:4420"}) {
		t.Fatalf("addresses %v", dp.tlsAddrs)
	}
	if again, _ := dp.subsystem(shard); again.PSK[nodeHosts[0]] == "" {
		t.Fatalf("the shard export changed for no reason: %+v", again)
	}

	// Another secret: new keys everywhere.
	before := s.PSK[host]
	a.TLS = tlsSecret(t, "2")
	reconcile("new secret")
	if s, _ = dp.subsystem(vol); s.PSK[host] == before || s.PSK[host] == "" || !s.Secure {
		t.Fatalf("volume after the secret changed: %+v", s)
	}

	// TLS off again.
	node.TLS = false
	a.Node, a.TLS = register(node), nil
	reconcile("off")
	if s, _ := dp.subsystem(shard); s.Secure || !s.AllowAnyHost {
		t.Fatalf("shard export with TLS off: %+v", s)
	}
	if dp.tlsPSK != "" || !slices.Equal(dp.tlsAddrs, []string{"10.0.0.2:4420"}) {
		t.Fatalf("TLS off: key %q, addresses %v", dp.tlsPSK, dp.tlsAddrs)
	}
}
