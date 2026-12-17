package cluster

import (
	"context"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"testing"
	"time"

	"korslab/controlplane/internal/schema"
)

// startEtcd runs a throwaway single-member etcd. Skips if no etcd binary is found
// (set NVX_ETCD_BIN, or put etcd on PATH; scripts/setup-dev.sh installs one).
func startEtcd(t *testing.T) string {
	t.Helper()
	bin := os.Getenv("NVX_ETCD_BIN")
	if bin == "" {
		if p, err := exec.LookPath("etcd"); err == nil {
			bin = p
		} else if p, _ := filepath.Abs("../../../.tools/bin/etcd"); fileExists(p) {
			bin = p
		} else {
			t.Skip("etcd binary not found")
		}
	}
	client, peer := freePort(t), freePort(t)
	cu, pu := fmt.Sprintf("http://127.0.0.1:%d", client), fmt.Sprintf("http://127.0.0.1:%d", peer)
	cmd := exec.Command(bin, "--data-dir", t.TempDir(), "--name", "t",
		"--listen-client-urls", cu, "--advertise-client-urls", cu,
		"--listen-peer-urls", pu, "--initial-advertise-peer-urls", pu,
		"--initial-cluster", "t="+pu, "--log-level", "error")
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = cmd.Process.Kill(); _, _ = cmd.Process.Wait() })
	ep := fmt.Sprintf("127.0.0.1:%d", client)
	for i := 0; i < 100; i++ {
		if c, err := net.DialTimeout("tcp", ep, 100*time.Millisecond); err == nil {
			c.Close()
			return ep
		}
		time.Sleep(50 * time.Millisecond)
	}
	t.Fatal("etcd did not start")
	return ""
}

func fileExists(p string) bool { _, err := os.Stat(p); return err == nil }

func freePort(t *testing.T) int {
	l, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	return l.Addr().(*net.TCPAddr).Port
}

func status(t *testing.T, c *Client, id string) (NodeStatus, bool) {
	t.Helper()
	ns, err := c.ListNodes(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	for _, n := range ns {
		if n.ID == id {
			return n, true
		}
	}
	return NodeStatus{}, false
}

func waitFor(t *testing.T, what string, cond func() bool) {
	t.Helper()
	for i := 0; i < 100; i++ {
		if cond() {
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
	t.Fatalf("timed out waiting for %s", what)
}

func TestNodeLifecycle(t *testing.T) {
	c, err := Dial([]string{startEtcd(t)}, 30*time.Second) // generous: etcd is slow to elect right after heavy tests
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	ctx := context.Background()

	n := schema.Node{ID: "node-a", Rack: "r1", WeightTB: 20, Addr: "10.0.0.1:4420"}
	if _, err := c.RegisterNode(ctx, n); err != nil {
		t.Fatal(err)
	}
	if s, ok := status(t, c, "node-a"); !ok || s.Up || s.Admin != schema.AdminIn {
		t.Fatalf("after register: %+v ok=%v (want registered, down, admin in)", s, ok)
	}

	// Heartbeat -> up.
	hctx, stop := context.WithCancel(ctx)
	done := make(chan error, 1)
	go func() { done <- c.Heartbeat(hctx, "node-a", "test", 3*time.Second, nil) }()
	waitFor(t, "node up", func() bool { s, _ := status(t, c, "node-a"); return s.Up })

	// Remove is refused while up; drain survives re-registration.
	if err := c.RemoveNode(ctx, "node-a"); err == nil {
		t.Fatal("remove of an up node was accepted")
	}
	if err := c.SetAdmin(ctx, "node-a", schema.AdminOut); err != nil {
		t.Fatal(err)
	}
	n.WeightTB = 30
	if _, err := c.RegisterNode(ctx, n); err != nil {
		t.Fatal(err)
	}
	if s, _ := status(t, c, "node-a"); s.Admin != schema.AdminOut || s.WeightTB != 30 {
		t.Fatalf("re-register must keep admin=out and refresh weight: %+v", s)
	}

	// Clean stop revokes the lease: down immediately, not after the TTL.
	stop()
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	if s, _ := status(t, c, "node-a"); s.Up {
		t.Fatal("node still up right after clean stop")
	}
	if err := c.RemoveNode(ctx, "node-a"); err != nil {
		t.Fatal(err)
	}
	if _, ok := status(t, c, "node-a"); ok {
		t.Fatal("node still listed after remove")
	}
}

func TestCrashedAgentExpiresAfterTTL(t *testing.T) {
	ep := startEtcd(t)
	agent, err := Dial([]string{ep}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	obs, _ := Dial([]string{ep}, 30*time.Second)
	defer obs.Close()
	ctx := context.Background()
	if _, err := agent.RegisterNode(ctx, schema.Node{ID: "node-b", Rack: "r1", WeightTB: 1}); err != nil {
		t.Fatal(err)
	}
	go func() { _ = agent.Heartbeat(ctx, "node-b", "test", 2*time.Second, nil) }()
	waitFor(t, "node up", func() bool { s, _ := status(t, obs, "node-b"); return s.Up })

	start := time.Now()
	agent.Close() // simulate a crash: no revoke, renewals just stop
	waitFor(t, "lease expiry", func() bool { s, _ := status(t, obs, "node-b"); return !s.Up })
	if d := time.Since(start); d < time.Second {
		t.Fatalf("node went down after %v; expected about the 2s TTL", d)
	}
}

func TestInvalidID(t *testing.T) {
	for _, id := range []string{"", "a/b", "has space", string(make([]byte, 65))} {
		if schema.ValidID(id) == nil {
			t.Errorf("id %q accepted", id)
		}
	}
}
