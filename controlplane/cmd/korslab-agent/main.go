// korslab-agent runs on every storage node. It registers the node in etcd and keeps a
// liveness lease. With --rpc it also runs the node's part of every replicated volume
// (internal/agent): shards, NVMe/TCP exports, the Nexus, and the in-sync commits the
// Nexus sends on --commit-socket. Later phases add: supervising korslab-dataplane,
// quota/QoS leases and the CSI node service.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"log/slog"
	"os"
	"os/signal"
	"path/filepath"
	"regexp"
	"strings"
	"syscall"
	"time"

	"korslab/controlplane/internal/agent"
	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/disks"
	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/schema"
)

var version = "dev"

func main() {
	host, _ := os.Hostname()
	var (
		endpoints = flag.String("etcd", "127.0.0.1:2379", "comma-separated etcd endpoints")
		id        = flag.String("id", host, "node id (unique, stable across restarts)")
		rack      = flag.String("rack", "default", "failure domain (rack) name")
		weight    = flag.Float64("weight-tb", 1, "placement weight: usable capacity in TB")
		addr      = flag.String("addr", "", "data-plane address host:port (NVMe-oF)")
		ttl       = flag.Duration("ttl", 15*time.Second, "liveness lease TTL (node is DOWN after this without heartbeats)")
		rpc       = flag.String("rpc", "", "data-plane JSON-RPC socket: run this node's part of replicated volumes")
		commit    = flag.String("commit-socket", "/var/tmp/korslab-agent.sock", "socket the Nexus sends in-sync commits to")
		prDir     = flag.String("pr-dir", "/var/lib/korslab/pr", "directory where the data plane keeps shard reservations across restarts")
		kekFile   = flag.String("kek-file", os.Getenv(keys.EnvFile), "KEK file for encrypted volume keys (default $KORSLAB_KEK_FILE)")
		tlsFile   = flag.String("tls-secret-file", os.Getenv(keys.EnvTLSFile), "cluster TLS secret, the same file on every storage node: serve and use NVMe/TCP with TLS 1.3 (default $KORSLAB_TLS_SECRET_FILE; empty: no TLS)")
		tlsClient = flag.Bool("tls-connect-only", false, "with --tls-secret-file: reach TLS nodes, but serve in clear (first step of turning TLS on in a running cluster)")
		nqn       = flag.String("nqn", agent.DefaultNQN, "NQN prefix of exported subsystems")

		diskOn    = flag.Bool("disks", false, "discover this node's disks and publish the inventory to etcd (read-only)")
		diskTiers = flag.String("disk-tiers", "", "comma-separated tiers Korslab may consider (nvme,ssd,hdd); empty: all")
		diskMin   = flag.String("disk-min-size", "", "smallest disk to consider, e.g. 100GiB")
		diskMax   = flag.String("disk-max-size", "", "largest disk to consider")
		diskModel = flag.String("disk-model", "", "regular expression the disk model must match")
		diskByID  = flag.String("disk-by-id", "", "comma-separated glob patterns over /dev/disk/by-id names (allow-list)")
		diskClaim = flag.String("disk-claim", schema.ClaimOff, "add eligible disks to the open pool (needs --disks and --rpc): off, manual (only those asked for with korsctl disk add) or auto (every eligible disk)")
		diskEvery = flag.Duration("disk-rescan", time.Minute, "rescan disks at least this often")
		diskRoot  = flag.String("disk-root", "", "testing: read sys/block, dev, dev/disk/by-id, proc/mountinfo and proc/swaps under this directory; no uevents")

		downOut    = flag.Duration("down-out-interval", cluster.DefaultDownOutInterval, "grace period after a node is marked DOWN before replacing its members")
		rebuildIn  = flag.Int("rebuild-inbound", cluster.DefaultMaxRebuildIn, "maximum PG rebuilds into this node at once")
		rebuildOut = flag.Int("rebuild-outbound", cluster.DefaultMaxRebuildOut, "maximum PG rebuilds out of this node at once")
		rebuildQoS = flag.Uint("rebuild-qos-mbps", 500, "rebuild bandwidth cap per target node in MB/s (0 = unlimited)")
		rebuildPar = flag.Uint("rebuild-parallel", 8, "PG rebuilds this node's Nexus volumes copy at once")
		noAutoMove = flag.Bool("no-auto-failover", false, "do not move a downed Nexus automatically (manual failover only)")
		noRebal    = flag.Bool("no-rebalance", false, "do not move PGs after a node is added, drained or reweighted")
		snapReap   = flag.Duration("snapshot-reap-after", agent.DefaultSnapshotReapAfter, "fail a snapshot still being created after this long (its owner went away); more than 45s")
		rebalFrac  = flag.Float64("rebalance-max-moving", cluster.DefaultMaxMovingFraction, "fraction of all PGs in the cluster that may move at once (at least one)")
		metricsAt  = flag.String("metrics-addr", "", "serve Prometheus metrics on this address, e.g. :9470 (empty: off)")
		nfsDir     = flag.String("nfs-dir", agent.DefaultNFSDir, "NFS gateways: mount points, NFS-Ganesha configs and pid files")
		nfsGanesha = flag.String("nfs-ganesha", agent.DefaultGanesha, "NFS-Ganesha binary of the NFS gateways")
		nfsGrace   = flag.Duration("nfs-grace", agent.DefaultNFSGrace, "NFSv4 grace period after a gateway starts (clients reclaim state)")
		nfsBind    = flag.String("nfs-bind", "", "address NFS gateways serve on (default: the host of --addr)")
	)
	flag.Parse()
	log := slog.New(slog.NewTextHandler(os.Stderr, nil)).With("node", *id)

	if err := schema.ValidID(*id); err != nil {
		log.Error("invalid id", "err", err)
		os.Exit(2)
	}
	if *weight <= 0 || *ttl < 2*time.Second {
		log.Error("weight-tb must be > 0 and ttl at least 2s")
		os.Exit(2)
	}

	var inv *agent.Inventory
	switch {
	case *diskClaim != schema.ClaimOff && *diskClaim != schema.ClaimManual && *diskClaim != schema.ClaimAuto:
		log.Error("--disk-claim must be off, manual or auto")
		os.Exit(2)
	case *diskClaim != schema.ClaimOff && (!*diskOn || *rpc == ""):
		log.Error("--disk-claim needs --disks and --rpc")
		os.Exit(2)
	}
	if *diskOn {
		p, err := diskPolicy(*diskTiers, *diskMin, *diskMax, *diskModel, *diskByID)
		if err != nil {
			log.Error("disk policy", "err", err)
			os.Exit(2)
		}
		sc := disks.Host(p)
		if *diskRoot != "" {
			r := *diskRoot
			sc = &disks.Scanner{SysBlock: filepath.Join(r, "sys/block"), DevDir: filepath.Join(r, "dev"),
				ByIDDir: filepath.Join(r, "dev/disk/by-id"), MountInfo: filepath.Join(r, "proc/mountinfo"),
				Swaps: filepath.Join(r, "proc/swaps"), Policy: p}
		}
		inv = &agent.Inventory{Node: *id, Scan: sc, Every: *diskEvery, Watch: *diskRoot == "", RPC: *rpc,
			Claim: *diskClaim, Log: log}
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	backoff := time.Second
	for ctx.Err() == nil {
		err := run(ctx, log, strings.Split(*endpoints, ","), schema.Node{
			ID: *id, Addr: *addr, Rack: *rack, WeightTB: *weight, TLS: *tlsFile != "" && !*tlsClient,
		}, *ttl, *rpc, *commit, *nqn, *prDir, *kekFile, *tlsFile, inv, *downOut, *rebuildIn, *rebuildOut, uint32(*rebuildQoS), uint32(*rebuildPar), *noAutoMove, *noRebal, *rebalFrac, *snapReap, *metricsAt,
			nfsConfig{dir: *nfsDir, ganesha: *nfsGanesha, grace: *nfsGrace, bind: *nfsBind})
		if ctx.Err() != nil {
			break
		}
		log.Warn("lost contact with etcd, retrying", "err", err, "in", backoff)
		select {
		case <-ctx.Done():
		case <-time.After(backoff):
		}
		backoff = min(2*backoff, 30*time.Second)
	}
	log.Info("stopped")
}

func run(ctx context.Context, log *slog.Logger, endpoints []string, n schema.Node, ttl time.Duration,
	rpc, commitSock, nqn, prDir, kekFile, tlsFile string, inv *agent.Inventory, downOut time.Duration, rebuildIn, rebuildOut int,
	rebuildQoS, rebuildPar uint32, noAutoMove, noRebal bool, rebalFrac float64, snapReap time.Duration,
	metricsAddr string, nfs nfsConfig) error {
	c, err := cluster.Dial(endpoints, 5*time.Second)
	if err != nil {
		return err
	}
	defer c.Close()
	var keyProvider keys.Provider
	if kekFile != "" {
		kp, err := keys.NewFileProvider(kekFile)
		if err != nil {
			return fmt.Errorf("KEK: %w", err)
		}
		defer kp.Close()
		keyProvider = kp
	}
	var tlsSecret *keys.TLSSecret
	if tlsFile != "" {
		if tlsSecret, err = keys.LoadTLSSecret(tlsFile); err != nil {
			return err
		}
	}

	rctx, cancel := context.WithTimeout(ctx, 5*time.Second)
	reg, err := c.RegisterNode(rctx, n)
	cancel()
	if err != nil {
		return fmt.Errorf("register: %w", err)
	}
	// Heartbeat, volume reconcile and commit server share one etcd connection; the first
	// to fail ends the others, and main reconnects.
	rctx, rcancel := context.WithCancel(ctx)
	defer rcancel()
	errc := make(chan error, 4)
	var ma *agent.Agent // serves /metrics
	go func() {
		err := c.Heartbeat(rctx, n.ID, version, ttl, func() {
			log.Info("node up", "rack", reg.Rack, "weight_tb", reg.WeightTB, "admin", reg.Admin, "ttl", ttl)
		})
		if err == nil && rctx.Err() == nil {
			err = errors.New("heartbeat ended")
		}
		errc <- err
	}()
	if rpc != "" {
		if n.Addr == "" {
			return errors.New("--rpc needs --addr (the NVMe/TCP listen address host:port)")
		}
		a := &agent.Agent{Node: reg, C: c, RPC: rpc, CommitSock: commitSock, NQN: nqn, Log: log, PRDir: prDir,
			Keys: keyProvider, TLS: tlsSecret, DownOutInterval: downOut, RebuildInbound: rebuildIn, RebuildOutbound: rebuildOut,
			RebuildQoSMbps: rebuildQoS, RebuildParallel: rebuildPar, NoAutoFailover: noAutoMove,
			NoRebalance: noRebal, RebalanceMaxMoving: rebalFrac, SnapshotReapAfter: snapReap, Version: version,
			NFSDir: nfs.dir, Ganesha: nfs.ganesha, NFSGrace: nfs.grace, NFSBind: nfs.bind}
		go func() { errc <- wrap("commit server", a.ServeCommits(rctx)) }()
		go func() { errc <- wrap("volumes", a.Run(rctx)) }()
		log.Info("volume agent on", "rpc", rpc, "commit_socket", commitSock)
		ma = a
	}
	if metricsAddr != "" {
		if ma == nil { // no --rpc: node and cluster series only
			ma = &agent.Agent{Node: reg, C: c, Log: log, Version: version, RebalanceMaxMoving: rebalFrac}
		}
		// A metrics port that cannot be bound is logged, not fatal: storage keeps running.
		go func() {
			if err := ma.ServeMetrics(rctx, metricsAddr); err != nil {
				log.Error("metrics server", "addr", metricsAddr, "err", err)
			}
		}()
	}
	if inv != nil {
		i := *inv
		i.C = c
		go func() { errc <- wrap("disk inventory", i.Run(rctx)) }()
	}
	err = <-errc
	if ctx.Err() != nil {
		return nil
	}
	if err == nil {
		err = errors.New("stopped")
	}
	return err
}

// nfsConfig holds the NFS gateway flags (Phase 3.5).
type nfsConfig struct {
	dir, ganesha, bind string
	grace              time.Duration
}

func wrap(what string, err error) error {
	if err == nil {
		return nil
	}
	return fmt.Errorf("%s: %w", what, err)
}

func diskPolicy(tiers, minSize, maxSize, model, byID string) (disks.Policy, error) {
	var p disks.Policy
	var err error
	for _, t := range splitList(tiers) {
		if t != "nvme" && t != "ssd" && t != "hdd" {
			return p, fmt.Errorf("tier %q: want nvme, ssd or hdd", t)
		}
		p.Tiers = append(p.Tiers, t)
	}
	if p.MinSize, err = disks.ParseSize(minSize); err != nil {
		return p, err
	}
	if p.MaxSize, err = disks.ParseSize(maxSize); err != nil {
		return p, err
	}
	if model != "" {
		if p.Model, err = regexp.Compile(model); err != nil {
			return p, err
		}
	}
	p.ByID = splitList(byID)
	for _, g := range p.ByID {
		if _, err := filepath.Match(g, ""); err != nil {
			return p, fmt.Errorf("by-id pattern %q: %w", g, err)
		}
	}
	return p, nil
}

func splitList(s string) []string {
	var out []string
	for _, f := range strings.Split(s, ",") {
		if f = strings.TrimSpace(f); f != "" {
			out = append(out, f)
		}
	}
	return out
}
