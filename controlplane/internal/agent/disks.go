package agent

import (
	"context"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"time"

	"nuvex/controlplane/internal/cluster"
	"nuvex/controlplane/internal/dataplane"
	"nuvex/controlplane/internal/disks"
	"nuvex/controlplane/internal/schema"
)

// Inventory keeps the node's disk records in etcd current (Phase 2 M4.5 discovery): a
// scan on start, on every kernel block uevent and at least every Every.
//
// Hot attach (M4.5b): with RPC set and Claim manual or auto, an eligible disk that an
// operator asked for (manual) or any eligible disk (auto) is added to the node's open
// pool. The agent probes it once more, then nvx_pool_add_disk opens it exclusively
// (O_EXCL: refused while anything mounts or holds it), checks its first and last MiB
// are still zero (require_empty) and only then formats it. A disk whose claim failed is
// not tried again automatically until the agent restarts.
type Inventory struct {
	Node  string
	C     *cluster.Client
	Scan  *disks.Scanner
	Every time.Duration // default 60 s
	Watch bool          // listen for kernel uevents (real hosts)
	RPC   string        // data-plane socket: pool membership and hot attach ("" : inventory only)
	Claim string        // schema.ClaimOff (default), ClaimManual or ClaimAuto
	Log   *slog.Logger

	failed map[string]string // disk id -> why its claim failed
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
	sctx, cancel := context.WithTimeout(ctx, 30*time.Second)
	defer cancel()
	if inv.RPC != "" {
		if err := inv.attach(sctx, ds); err != nil {
			inv.Log.Warn("disk attach", "err", err)
		}
	}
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

// attach marks this pool's disks and adds the disks to claim. ds is updated in place.
func (inv *Inventory) attach(ctx context.Context, ds []schema.Disk) error {
	dp, err := dataplane.Dial(inv.RPC, 10*time.Minute) // formatting a large disk takes a while
	if err != nil {
		return fmt.Errorf("data plane: %w", err)
	}
	defer dp.Close()
	var pool dataplane.Pool
	if err := dp.Call("nvx_pool_info", nil, &pool); err != nil {
		return nil // no pool open (yet): nothing to add to
	}
	for i := range ds {
		if d := &ds[i]; d.State == schema.DiskMember {
			if d.PoolUUID == pool.UUID {
				d.Reason = fmt.Sprintf("this node's pool, disk %d", d.PoolDiskID)
			} else {
				d.Reason = fmt.Sprintf("another Nuvex pool (%s, disk %d): not used", d.PoolUUID, d.PoolDiskID)
			}
		}
	}
	reqs, err := inv.C.ListDiskClaims(ctx, inv.Node)
	if err != nil {
		return err
	}
	if inv.failed == nil {
		inv.failed = map[string]string{}
	}
	present := map[string]bool{}
	for i := range ds {
		d := &ds[i]
		present[d.ID] = true
		req, asked := reqs[d.ID]
		if asked && req.Error != "" {
			asked = false // already answered; the operator deletes or re-requests it
		}
		switch {
		case asked && inv.Claim == schema.ClaimOff:
			inv.finish(ctx, d.ID, req, "disk claiming is off on this node (nuvex-agent --disk-claim manual|auto)")
		case asked && d.State != schema.DiskEligible:
			inv.finish(ctx, d.ID, req, fmt.Sprintf("disk is %s: %s", d.State, d.Reason))
		case d.State != schema.DiskEligible || inv.Claim == schema.ClaimOff:
		case asked || (inv.Claim == schema.ClaimAuto && inv.failed[d.ID] == ""):
			msg := ""
			if err := inv.claim(dp, d, pool.UUID); err != nil {
				msg = err.Error()
				inv.failed[d.ID] = msg
				d.State, d.Reason = schema.DiskIneligible, "claim failed: "+msg
				inv.Log.Error("disk claim failed", "id", d.ID, "dev", d.Path, "err", err)
			} else {
				delete(inv.failed, d.ID)
			}
			if asked {
				inv.finish(ctx, d.ID, req, msg)
			}
		case inv.failed[d.ID] != "":
			d.State, d.Reason = schema.DiskIneligible, "claim failed: "+inv.failed[d.ID]
		}
	}
	for id, req := range reqs {
		if !present[id] && req.Error == "" {
			inv.finish(ctx, id, req, "no such disk on this node")
		}
	}
	return nil
}

func (inv *Inventory) finish(ctx context.Context, id string, req schema.DiskClaim, msg string) {
	if err := inv.C.FinishDiskClaim(ctx, inv.Node, id, req, msg); err != nil {
		inv.Log.Warn("disk claim request", "id", id, "err", err)
	}
}

// claim adds d to the pool. The device is named by its /dev/disk/by-id link when it has
// one, so the pool finds it under the same name after a reboot.
func (inv *Inventory) claim(dp *dataplane.Client, d *schema.Disk, poolUUID string) error {
	path := d.Path
	if len(d.ByID) > 0 {
		path = filepath.Join(inv.Scan.ByIDDir, d.ByID[0])
	}
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	c, err := disks.Probe(f, int64(d.SizeBytes))
	f.Close()
	if err != nil {
		return err
	}
	if !c.Empty {
		return fmt.Errorf("no longer empty: %s", c.What)
	}
	label := d.ID
	if len(label) > 63 {
		label = label[len(label)-63:]
	}
	inv.Log.Info("adding disk to the pool", "id", d.ID, "dev", path, "tier", d.Tier, "size_gib", d.SizeBytes>>30)
	var res dataplane.AddDiskResult
	if err := dp.Call("nvx_pool_add_disk", map[string]any{"path": path, "tier": d.Tier, "label": label,
		"require_empty": true}, &res); err != nil {
		return err
	}
	d.State, d.PoolUUID, d.PoolDiskID = schema.DiskMember, poolUUID, uint16(res.DiskID)
	d.Reason = fmt.Sprintf("this node's pool, disk %d", res.DiskID)
	inv.Log.Info("disk added", "id", d.ID, "dev", path, "pool_disk_id", res.DiskID)
	return nil
}
