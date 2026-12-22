package agent

import (
	"bytes"
	"context"
	"encoding/hex"
	"errors"
	"io"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/schema"
)

func agentKEK(t *testing.T, b byte) (*keys.FileProvider, string) {
	t.Helper()
	p := filepath.Join(t.TempDir(), "kek")
	if err := os.WriteFile(p, bytes.Repeat([]byte{b}, keys.KeySize), 0o600); err != nil {
		t.Fatal(err)
	}
	kp, err := keys.NewFileProvider(p)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(kp.Close)
	return kp, p
}

func TestAgentEncryptedVolume(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	c, err := cluster.Dial([]string{startAgentEtcd(t)}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	node := schema.Node{ID: "node-0", Rack: "r0", WeightTB: 1, Addr: "10.0.0.1:4420"}
	if _, err := c.RegisterNode(ctx, node); err != nil {
		t.Fatal(err)
	}
	go func() { _ = c.Heartbeat(ctx, node.ID, "test", 5*time.Second, nil) }()
	deadline := time.Now().Add(5 * time.Second)
	for {
		ns, _ := c.ListNodes(ctx)
		if len(ns) == 1 && ns[0].Up {
			node = ns[0].Node
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("node did not become up")
		}
		time.Sleep(20 * time.Millisecond)
	}
	dp := startFakeDP(t)
	kp, kekPath := agentKEK(t, 0x33)
	c.SetKeyProvider(kp)
	v, err := c.CreateVolume(ctx, cluster.CreateVolumeOpts{Name: "pvc-enc", SizeBytes: 8 << 20,
		Replicas: 1, Encrypted: true})
	if err != nil {
		t.Fatal(err)
	}
	a := &Agent{Node: node, C: c, RPC: dp.path, CommitSock: filepath.Join(t.TempDir(), "commit.sock"),
		Log: slog.New(slog.NewTextHandler(io.Discard, nil)), QoSLeaseTTL: 5 * time.Second, QoSLeaseRenew: time.Second}

	// Without a KEK provider the encrypted Nexus is refused, never started in plaintext.
	if err := a.Reconcile(ctx); err == nil || !strings.Contains(err.Error(), "KEK provider") {
		t.Fatalf("reconcile without key provider: %v", err)
	}
	if _, ok := dp.rvol(v.Name); ok {
		t.Fatal("encrypted volume started without a key")
	}

	// With a different KEK the record fails to unwrap and the Nexus still does not start.
	wrong, _ := agentKEK(t, 0x44)
	a.Keys = wrong
	if err := a.Reconcile(ctx); err == nil || !strings.Contains(err.Error(), "unwrap") {
		t.Fatalf("reconcile with wrong KEK: %v", err)
	}
	if _, ok := dp.rvol(v.Name); ok {
		t.Fatal("encrypted volume started with the wrong KEK")
	}

	// The matching KEK hands the exact DEK to the data plane once a generation is claimed.
	agentKP, err := keys.NewFileProvider(kekPath)
	if err != nil {
		t.Fatal(err)
	}
	defer agentKP.Close()
	a.Keys = agentKP
	if err := a.Reconcile(ctx); err != nil {
		t.Fatalf("reconcile with matching KEK: %v", err)
	}
	rv, ok := dp.rvol(v.Name)
	if !ok || !rv.Encrypted || rv.KeyID != v.LineageID {
		t.Fatalf("encrypted rvol: %+v ok=%v", rv, ok)
	}
	rec, err := c.GetKeyRecord(ctx, v.LineageID)
	if err != nil {
		t.Fatal(err)
	}
	dek, err := kp.Unwrap(rec.WrappedDEK, rec.KEKID, rec.LineageID)
	if err != nil {
		t.Fatal(err)
	}
	if rv.DEK != hex.EncodeToString(dek) {
		t.Fatal("data plane received a different DEK")
	}
	keys.ZeroBytes(dek)

	// A changed key record fails reconciliation rather than silently reusing the old DEK.
	// Stop the fake Nexus first so a fresh start must unwrap the key again.
	if _, rpcErr := dp.call("nvx_rvol_delete", []byte(`{"name":"`+v.Name+`"}`)); rpcErr != nil {
		t.Fatal(rpcErr)
	}
	if err := c.DeleteKeyRecord(ctx, v.LineageID); err != nil {
		t.Fatal(err)
	}
	if err := a.Reconcile(ctx); err == nil || !strings.Contains(err.Error(), "key") {
		t.Fatalf("reconcile with missing key: %v", err)
	}
	if _, ok := dp.rvol(v.Name); ok {
		t.Fatal("encrypted volume restarted without its key record")
	}

	// Restore the key record, start again, then delete the volume: teardown wipes the
	// data plane copy and the last lineage member removes the key record.
	if err := c.PutKeyRecord(ctx, rec); err != nil {
		t.Fatal(err)
	}
	if err := a.Reconcile(ctx); err != nil {
		t.Fatalf("reconcile after restoring key: %v", err)
	}
	if _, ok := dp.rvol(v.Name); !ok {
		t.Fatal("encrypted volume did not restart after restoring key")
	}
	if _, err := c.DeleteVolume(ctx, v.UUID); err != nil {
		t.Fatal(err)
	}
	if err := a.Reconcile(ctx); err != nil {
		t.Fatalf("reconcile delete: %v", err)
	}
	if _, ok := dp.rvol(v.Name); ok {
		t.Fatal("rvol still exists after delete")
	}
	if !dp.wasDeletedWithKey(v.Name) {
		t.Fatal("data plane rvol was deleted without a DEK (or never received one)")
	}
	if _, err := c.GetKeyRecord(ctx, v.LineageID); !errors.Is(err, cluster.ErrKeyNotFound) {
		t.Fatalf("key record after last lineage member deleted: %v", err)
	}
}
