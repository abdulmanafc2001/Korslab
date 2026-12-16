package agent

import (
	"context"
	"log/slog"
	"time"

	"nuvex/controlplane/internal/cluster"
	"nuvex/controlplane/internal/disks"
)

// Inventory keeps the node's disk records in etcd current (Phase 2 M4.5 discovery): a
// scan on start, on every kernel block uevent and at least every Every.
type Inventory struct {
	Node  string
	C     *cluster.Client
	Scan  *disks.Scanner
	Every time.Duration // default 60 s
	Watch bool          // listen for kernel uevents (real hosts)
	Log   *slog.Logger
}

func (inv *Inventory) Run(ctx context.Context) error {
	every := inv.Every
	if every <= 0 {
		every = time.Minute
	}
	kick := make(chan struct{}, 1)
	poke := func() {
		select {
		case kick <- struct{}{}:
		default:
		}
	}
	if inv.Watch {
		go func() {
			err := disks.WatchBlock(ctx, func(action, dev string) {
				inv.Log.Debug("block uevent", "action", action, "dev", dev)
				poke()
			})
			if ctx.Err() == nil {
				inv.Log.Warn("disk uevents unavailable, rescanning every interval only", "err", err, "every", every)
			}
		}()
	}
	last := map[string]string{} // id -> state + reason, to log changes only
	t := time.NewTicker(every)
	defer t.Stop()
	for {
		if err := inv.once(ctx, last); err != nil {
			if ctx.Err() != nil {
				return nil
			}
			inv.Log.Warn("disk inventory", "err", err)
		}
		select {
		case <-ctx.Done():
			return nil
		case <-t.C:
		case <-kick:
			// Events come in bursts (a disk and its partitions); let udev settle.
			select {
			case <-ctx.Done():
				return nil
			case <-time.After(time.Second):
			}
		}
	}
}

func (inv *Inventory) once(ctx context.Context, last map[string]string) error {
	ds, err := inv.Scan.Scan(inv.Node)
	if err != nil {
		return err
	}
	sctx, cancel := context.WithTimeout(ctx, 10*time.Second)
	defer cancel()
	if _, _, err := inv.C.SyncDisks(sctx, inv.Node, ds); err != nil {
		return err
	}
	now := map[string]bool{}
	for _, d := range ds {
		now[d.ID] = true
		if s := d.State + " " + d.Reason; last[d.ID] != s {
			last[d.ID] = s
			inv.Log.Info("disk", "id", d.ID, "dev", d.Path, "tier", d.Tier, "size_gib", d.SizeBytes>>30,
				"state", d.State, "reason", d.Reason)
		}
	}
	for id := range last {
		if !now[id] {
			delete(last, id)
			inv.Log.Info("disk gone", "id", id)
		}
	}
	return nil
}
