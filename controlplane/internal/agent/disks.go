package agent

import (
	"context"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/dataplane"
	"korslab/controlplane/internal/disks"
	"korslab/controlplane/internal/schema"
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
//
// Removal (M4.5c): for a remove request (korsctl disk remove) the agent starts draining
// the member (nvx_pool_drain_disk: the data plane moves its extents to the other disks
// in the background), notes the progress in the request every couple of seconds, and
// once nothing is left removes it (nvx_pool_remove_disk with wipe: both superblock
// copies zeroed, so the disk shows as empty again). Auto claim does not take back a disk
// it removed while it runs; korsctl disk add does.
type Inventory struct {
	Node  string
	C     *cluster.Client
	Scan  *disks.Scanner
	Every time.Duration // default 60 s
	Watch bool          // listen for kernel uevents (real hosts)
	RPC   string        // data-plane socket: pool membership and hot attach ("" : inventory only)
	Claim string        // schema.ClaimOff (default), ClaimManual or ClaimAuto
	Log   *slog.Logger

	failed  map[string]string // disk id -> why its claim failed
	removed map[string]bool   // disks this agent removed from the pool
	busy    bool              // a removal is draining: rescan soon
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
		var soon <-chan time.Time
		if inv.busy {
			soon = time.After(2 * time.Second) // follow a drain closely
		}
		select {
		case <-ctx.Done():
			return nil
		case <-t.C:
		case <-soon:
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
	members := map[uint32]dataplane.PoolDisk{}
	for _, pd := range pool.Disks {
		members[pd.DiskID] = pd
	}
	for i := range ds {
		if d := &ds[i]; d.State == schema.DiskMember {
			pd, ok := members[uint32(d.PoolDiskID)]
			switch {
			case d.PoolUUID != pool.UUID:
				d.Reason = fmt.Sprintf("another Korslab pool (%s, disk %d): not used", d.PoolUUID, d.PoolDiskID)
			case ok && pd.State == "draining":
				d.Reason = fmt.Sprintf("this node's pool, disk %d, draining: %d extents left", d.PoolDiskID, pd.DataExtents)
			case ok && pd.State == "failed":
				d.Reason = fmt.Sprintf("this node's pool, disk %d, failed: replace it (korsctl disk replace)", d.PoolDiskID)
			case ok && pd.State == "removed":
				// Removed, but the wipe did not happen: the superblock is still there.
				d.State, d.Reason = schema.DiskIneligible, fmt.Sprintf("removed from this node's pool (disk %d), not wiped", d.PoolDiskID)
			default:
				d.Reason = fmt.Sprintf("this node's pool, disk %d", d.PoolDiskID)
			}
		}
	}
	reqs, err := inv.C.ListDiskClaims(ctx, inv.Node)
	if err != nil {
		return err
	}
	if inv.failed == nil {
		inv.failed = map[string]string{}
		inv.removed = map[string]bool{}
	}
	inv.busy = false
	present := map[string]bool{}
	for i := range ds {
		d := &ds[i]
		present[d.ID] = true
		req, asked := reqs[d.ID]
		if asked && req.Error != "" {
			asked = false // already answered; the operator deletes or re-requests it
		}
		if asked && req.Action == schema.DiskRemove {
			inv.remove(ctx, dp, &pool, members, d, req)
			continue
		}
		if asked && req.Action == schema.DiskReplace {
			inv.replace(ctx, dp, &pool, members, d, req)
			continue
		}
		if asked {
			delete(inv.removed, d.ID) // korsctl disk add takes it back
		}
		if inv.removed[d.ID] && d.State == schema.DiskEligible {
			d.Reason = "removed from the pool on request; auto claim leaves it alone (korsctl disk add takes it back)"
		}
		switch {
		case asked && inv.Claim == schema.ClaimOff:
			inv.finish(ctx, d.ID, req, "disk claiming is off on this node (korslab-agent --disk-claim manual|auto)")
		case asked && d.State != schema.DiskEligible:
			inv.finish(ctx, d.ID, req, fmt.Sprintf("disk is %s: %s", d.State, d.Reason))
		case d.State != schema.DiskEligible || inv.Claim == schema.ClaimOff:
		case asked || (inv.Claim == schema.ClaimAuto && inv.failed[d.ID] == "" && !inv.removed[d.ID]):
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

// remove advances a remove request for d: start the drain, report progress, remove.
func (inv *Inventory) remove(ctx context.Context, dp *dataplane.Client, pool *dataplane.Pool,
	members map[uint32]dataplane.PoolDisk, d *schema.Disk, req schema.DiskClaim) {
	pd, ok := members[uint32(d.PoolDiskID)]
	if d.State != schema.DiskMember || d.PoolUUID != pool.UUID || !ok || pd.State == "removed" {
		inv.finish(ctx, d.ID, req, fmt.Sprintf("disk is not in this node's pool (%s: %s)", d.State, d.Reason))
		return
	}
	if pd.State == "active" || (pd.State == "draining" && pool.DrainError != "" && req.Progress == "") {
		// Start (or, after a stop, restart) the drain.
		var res dataplane.DrainResult
		err := dp.Call("nvx_pool_drain_disk", map[string]any{"disk_id": pd.DiskID, "any_tier": req.AnyTier}, &res)
		if err != nil {
			msg := err.Error()
			if strings.Contains(msg, "No space left") {
				msg = "the pool's other disks of its tier cannot hold its data (korsctl disk remove --any-tier lets it move to other tiers)"
			}
			inv.finish(ctx, d.ID, req, "drain: "+msg)
			return
		}
		inv.Log.Info("draining disk", "id", d.ID, "dev", d.Path, "pool_disk_id", pd.DiskID, "extents", res.DrainPending)
		pd.DataExtents = res.DrainPending
		pool.DrainError = ""
	}
	if pool.DrainError != "" {
		inv.finish(ctx, d.ID, req, "drain stopped: "+pool.DrainError+" (request the removal again to retry)")
		return
	}
	if pd.DataExtents > 0 {
		inv.busy = true
		d.Reason = fmt.Sprintf("this node's pool, disk %d, draining: %d extents left", pd.DiskID, pd.DataExtents)
		if p := fmt.Sprintf("draining: %d extents left", pd.DataExtents); p != req.Progress {
			req.Progress = p
			if err := inv.C.UpdateDiskClaim(ctx, inv.Node, d.ID, req); err != nil {
				inv.Log.Warn("disk claim request", "id", d.ID, "err", err)
			}
		}
		return
	}
	var res dataplane.RemoveResult
	if err := dp.Call("nvx_pool_remove_disk", map[string]any{"disk_id": pd.DiskID, "wipe": true}, &res); err != nil {
		inv.finish(ctx, d.ID, req, "remove: "+err.Error())
		return
	}
	inv.removed[d.ID] = true
	d.State, d.PoolUUID, d.PoolDiskID = schema.DiskEligible, "", 0
	d.Reason = "removed from the pool on request; auto claim leaves it alone (korsctl disk add takes it back)"
	if !res.Wiped {
		d.State, d.Reason = schema.DiskIneligible, "removed from this node's pool, not wiped"
	}
	inv.Log.Info("disk removed", "id", d.ID, "dev", d.Path, "pool_disk_id", pd.DiskID, "wiped", res.Wiped)
	inv.finish(ctx, d.ID, req, "")
}

// replace puts the empty disk d into the slot of the failed member req.ReplaceDiskID.
func (inv *Inventory) replace(ctx context.Context, dp *dataplane.Client, pool *dataplane.Pool,
	members map[uint32]dataplane.PoolDisk, d *schema.Disk, req schema.DiskClaim) {
	pd, ok := members[uint32(req.ReplaceDiskID)]
	if !ok || (pd.State != "failed" && pd.State != "missing") {
		inv.finish(ctx, d.ID, req, fmt.Sprintf("pool disk %d is not failed or missing", req.ReplaceDiskID))
		return
	}
	if d.State != schema.DiskEligible {
		inv.finish(ctx, d.ID, req, fmt.Sprintf("disk is %s: %s", d.State, d.Reason))
		return
	}
	path := d.Path
	if len(d.ByID) > 0 {
		path = filepath.Join(inv.Scan.ByIDDir, d.ByID[0])
	}
	f, err := os.Open(path)
	if err != nil {
		inv.finish(ctx, d.ID, req, err.Error())
		return
	}
	c, err := disks.Probe(f, int64(d.SizeBytes))
	f.Close()
	if err != nil {
		inv.finish(ctx, d.ID, req, err.Error())
		return
	}
	if !c.Empty {
		inv.finish(ctx, d.ID, req, fmt.Sprintf("no longer empty: %s", c.What))
		return
	}
	label := d.ID
	if len(label) > 63 {
		label = label[len(label)-63:]
	}
	inv.Log.Info("replacing pool disk", "id", d.ID, "dev", path, "old_pool_disk_id", pd.DiskID)
	var res dataplane.ReplaceResult
	if err := dp.Call("nvx_pool_replace_disk", map[string]any{"disk_id": pd.DiskID, "path": path,
		"label": label, "require_empty": true}, &res); err != nil {
		inv.finish(ctx, d.ID, req, "replace: "+err.Error())
		return
	}
	d.State, d.PoolUUID, d.PoolDiskID = schema.DiskMember, pool.UUID, uint16(res.DiskID)
	d.Reason = fmt.Sprintf("this node's pool, disk %d", res.DiskID)
	inv.Log.Info("pool disk replaced", "id", d.ID, "dev", path, "pool_disk_id", res.DiskID)
	inv.finish(ctx, d.ID, req, "")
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
