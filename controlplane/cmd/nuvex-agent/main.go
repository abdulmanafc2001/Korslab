// nuvex-agent runs on every storage node. It registers the node in etcd and keeps a
// liveness lease. With --rpc it also runs the node's part of every replicated volume
// (internal/agent): shards, NVMe/TCP exports, the Nexus, and the in-sync commits the
// Nexus sends on --commit-socket. Later phases add: supervising nuvex-dataplane,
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
	"strings"
	"syscall"
	"time"

	"nuvex/controlplane/internal/agent"
	"nuvex/controlplane/internal/cluster"
	"nuvex/controlplane/internal/schema"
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
		ttl       = flag.Duration("ttl", 10*time.Second, "liveness lease TTL")
		rpc       = flag.String("rpc", "", "data-plane JSON-RPC socket: run this node's part of replicated volumes")
		commit    = flag.String("commit-socket", "/var/tmp/nuvex-agent.sock", "socket the Nexus sends in-sync commits to")
		nqn       = flag.String("nqn", agent.DefaultNQN, "NQN prefix of exported subsystems")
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

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	backoff := time.Second
	for ctx.Err() == nil {
		err := run(ctx, log, strings.Split(*endpoints, ","), schema.Node{
			ID: *id, Addr: *addr, Rack: *rack, WeightTB: *weight,
		}, *ttl, *rpc, *commit, *nqn)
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
	rpc, commitSock, nqn string) error {
	c, err := cluster.Dial(endpoints, 5*time.Second)
	if err != nil {
		return err
	}
	defer c.Close()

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
	errc := make(chan error, 3)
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
		a := &agent.Agent{Node: reg, C: c, RPC: rpc, CommitSock: commitSock, NQN: nqn, Log: log}
		go func() { errc <- wrap("commit server", a.ServeCommits(rctx)) }()
		go func() { errc <- wrap("volumes", a.Run(rctx)) }()
		log.Info("volume agent on", "rpc", rpc, "commit_socket", commitSock)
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

func wrap(what string, err error) error {
	if err == nil {
		return nil
	}
	return fmt.Errorf("%s: %w", what, err)
}
