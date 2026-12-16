// nuvex-agent runs on every storage node. Today it registers the node in etcd and keeps
// a liveness lease. Later phases add: supervising nuvex-dataplane, applying PG maps,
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
		}, *ttl)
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

func run(ctx context.Context, log *slog.Logger, endpoints []string, n schema.Node, ttl time.Duration) error {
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
	err = c.Heartbeat(ctx, n.ID, version, ttl, func() {
		log.Info("node up", "rack", reg.Rack, "weight_tb", reg.WeightTB, "admin", reg.Admin, "ttl", ttl)
	})
	if err == nil && ctx.Err() == nil {
		err = errors.New("heartbeat ended")
	}
	return err
}
