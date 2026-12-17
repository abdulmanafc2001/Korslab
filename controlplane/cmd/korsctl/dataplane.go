package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"strconv"
	"strings"
	"text/tabwriter"
	"time"

	"korslab/controlplane/internal/dataplane"
)

func dataplaneCommand(sock string, timeout time.Duration, asJSON bool, args []string) error {
	// The global flag parser stops at the command, so also accept --json after it.
	rest := args[:0]
	for _, a := range args {
		if a == "--json" || a == "-json" {
			asJSON = true
			continue
		}
		rest = append(rest, a)
	}
	args = rest
	if len(args) < 2 {
		return fmt.Errorf("usage: korsctl %s <command>", args[0])
	}
	c, err := dataplane.Dial(sock, timeout)
	if err != nil {
		return fmt.Errorf("connect %s: %w", sock, err)
	}
	defer c.Close()
	switch args[0] + " " + args[1] {
	case "volume create":
		return volumeCreate(c, asJSON, args[2:])
	case "volume grow":
		return volumeGrow(c, asJSON, args[2:])
	case "volume list":
		return volumeList(c, asJSON, args[2:])
	case "volume info":
		return volumeInfo(c, asJSON, args[2:])
	case "volume snapshot":
		return volumeSnapshot(c, asJSON, args[2:])
	case "volume clone":
		return volumeClone(c, asJSON, args[2:])
	case "volume restore":
		return volumeRestore(c, asJSON, args[2:])
	case "volume delete":
		return volumeDelete(c, asJSON, args[2:])
	case "nexus list":
		return nexusList(c, asJSON, args[2:])
	case "nexus info":
		return nexusInfo(c, asJSON, args[2:])
	case "pool open":
		return poolOpen(c, asJSON, args[2:])
	case "pool add-disk":
		return poolAddDisk(c, asJSON, args[2:])
	case "pool info":
		return poolInfo(c, asJSON, args[2:])
	case "pool drain-disk":
		return poolDrainDisk(c, asJSON, args[2:])
	case "pool remove-disk":
		return poolRemoveDisk(c, asJSON, args[2:])
	case "pool mark-disk-failed":
		return poolMarkDiskFailed(c, asJSON, args[2:])
	case "pool replace-disk":
		return poolReplaceDisk(c, asJSON, args[2:])
	default:
		return fmt.Errorf("unknown data-plane command %q %q", args[0], args[1])
	}
}

func newFlagSet(name string) *flag.FlagSet {
	fs := flag.NewFlagSet(name, flag.ExitOnError)
	fs.SetOutput(os.Stderr)
	return fs
}

func volumeCreate(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("volume create")
	name := fs.String("name", "", "volume name (max 63 bytes)")
	size := fs.String("size", "", "logical size, e.g. 100GiB")
	tier := fs.String("tier", "any", "preferred tier: nvme, ssd, hdd or any")
	thick := fs.Bool("thick", false, "reserve every extent at creation (thick provisioned)")
	fs.Parse(args)
	if fs.NArg() != 0 {
		return fmt.Errorf("unexpected arguments: %s", strings.Join(fs.Args(), " "))
	}
	if *name == "" {
		return fmt.Errorf("--name is required")
	}
	if *size == "" {
		return fmt.Errorf("--size is required")
	}
	t, err := normalizeTier(*tier)
	if err != nil {
		return err
	}
	sizeMB, err := sizeToMB(*size)
	if err != nil {
		return err
	}
	var created string
	if err := c.Call("nvx_vol_create", map[string]any{"name": *name, "size_mb": sizeMB, "tier": t, "thick": *thick}, &created); err != nil {
		return err
	}
	if asJSON {
		return printJSON(created)
	}
	provisioned := "thin"
	if *thick {
		provisioned = "thick"
	}
	fmt.Printf("created %s-provisioned volume %s (%d MiB, tier %s)\n", provisioned, created, sizeMB, t)
	return nil
}

// sizeToMB parses SIZE (100GiB, 1TiB, ...) and rounds it up to whole MiB, the unit of
// nvx_vol_create and nvx_vol_grow.
func sizeToMB(size string) (uint64, error) {
	bytes, err := parseSize(size)
	if err != nil {
		return 0, err
	}
	const mib = uint64(1 << 20)
	sizeMB := bytes / mib
	if bytes%mib != 0 {
		sizeMB++
	}
	if sizeMB == 0 {
		return 0, fmt.Errorf("size must be at least 1 MiB")
	}
	if sizeMB > (1 << 40) {
		return 0, fmt.Errorf("size is too large")
	}
	return sizeMB, nil
}

// GrowResult is the nvx_vol_grow result.
type GrowResult struct {
	Name    string `json:"name"`
	SizeMB  uint64 `json:"size_mb"`
	PGCount uint32 `json:"pg_count"`
}

func volumeGrow(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("volume grow")
	fs.Parse(args)
	if fs.NArg() != 2 {
		return fmt.Errorf("usage: korsctl volume grow NAME SIZE")
	}
	sizeMB, err := sizeToMB(fs.Arg(1))
	if err != nil {
		return err
	}
	var r GrowResult
	if err := c.Call("nvx_vol_grow", map[string]any{"name": fs.Arg(0), "size_mb": sizeMB}, &r); err != nil {
		return err
	}
	if asJSON {
		return printJSON(r)
	}
	fmt.Printf("grew volume %s to %d MiB (%d PGs)\n", r.Name, r.SizeMB, r.PGCount)
	return nil
}

func volumeList(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("volume list")
	fs.Parse(args)
	if fs.NArg() != 0 {
		return fmt.Errorf("usage: korsctl volume list")
	}
	var vols []dataplane.Volume
	if err := c.Call("nvx_vol_list", nil, &vols); err != nil {
		return err
	}
	if asJSON {
		return printJSON(vols)
	}
	if len(vols) == 0 {
		fmt.Println("no volumes")
		return nil
	}
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "NAME\tID\tKIND\tSIZE_MB\tALLOC_MB\tSHARED_MB\tPG\tTIER\tORIGIN")
	for _, v := range vols {
		fmt.Fprintf(w, "%s\t%d\t%s\t%d\t%d\t%d\t%d\t%s\t%s\n", v.Name, v.ID, volumeKind(v), v.SizeMB,
			v.AllocatedMB, v.SharedMB, v.PGCount, v.Tier, volumeOrigin(v))
	}
	return w.Flush()
}

func volumeInfo(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("volume info")
	fs.Parse(args)
	if fs.NArg() != 1 {
		return fmt.Errorf("usage: korsctl volume info NAME")
	}
	name := fs.Arg(0)
	var vols []dataplane.Volume
	if err := c.Call("nvx_vol_list", nil, &vols); err != nil {
		return err
	}
	var vol *dataplane.Volume
	for i := range vols {
		if vols[i].Name == name {
			vol = &vols[i]
			break
		}
	}
	if vol == nil {
		return fmt.Errorf("volume %q not found", name)
	}
	var nx dataplane.Nexus
	if err := c.Call("nvx_nexus_info", map[string]any{"name": name}, &nx); err != nil {
		return err
	}
	if asJSON {
		return printJSON(struct {
			Volume dataplane.Volume `json:"volume"`
			Nexus  dataplane.Nexus  `json:"nexus"`
		}{*vol, nx})
	}
	kv("name", vol.Name)
	kv("id", vol.ID)
	kv("kind", volumeKind(*vol))
	kv("size_mb", vol.SizeMB)
	kv("allocated_mb", vol.AllocatedMB)
	kv("shared_mb", vol.SharedMB)
	kv("tier", vol.Tier)
	kv("provisioning", map[bool]string{true: "thick", false: "thin"}[vol.Thick])
	kv("origin", volumeOrigin(*vol))
	kv("pg_count", nx.PGCount)
	kv("segment_mb", nx.SegmentMB)
	kv("read_only", nx.ReadOnly)
	kv("uuid", nx.UUID)
	kv("targets", strings.Join(nx.Targets, ", "))
	return nil
}

func volumeSnapshot(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("volume snapshot")
	fs.Parse(args)
	if fs.NArg() != 2 {
		return fmt.Errorf("usage: korsctl volume snapshot VOLUME NAME")
	}
	src, name := fs.Arg(0), fs.Arg(1)
	var created string
	if err := c.Call("nvx_vol_snapshot", map[string]any{"volume": src, "name": name}, &created); err != nil {
		return err
	}
	if asJSON {
		return printJSON(created)
	}
	fmt.Printf("created snapshot %s of %s\n", created, src)
	return nil
}

func volumeClone(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("volume clone")
	fs.Parse(args)
	if fs.NArg() != 2 {
		return fmt.Errorf("usage: korsctl volume clone SNAPSHOT NAME")
	}
	src, name := fs.Arg(0), fs.Arg(1)
	var created string
	if err := c.Call("nvx_vol_clone", map[string]any{"snapshot": src, "name": name}, &created); err != nil {
		return err
	}
	if asJSON {
		return printJSON(created)
	}
	fmt.Printf("created clone %s of %s\n", created, src)
	return nil
}

func volumeRestore(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("volume restore")
	fs.Parse(args)
	if fs.NArg() != 2 {
		return fmt.Errorf("usage: korsctl volume restore VOLUME SNAPSHOT")
	}
	vol, snap := fs.Arg(0), fs.Arg(1)
	var ok bool
	if err := c.Call("nvx_vol_restore", map[string]any{"volume": vol, "snapshot": snap}, &ok); err != nil {
		return err
	}
	if !ok {
		return fmt.Errorf("restore returned false")
	}
	if asJSON {
		return printJSON(true)
	}
	fmt.Printf("restored %s from %s\n", vol, snap)
	return nil
}

func volumeDelete(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("volume delete")
	fs.Parse(args)
	if fs.NArg() != 1 {
		return fmt.Errorf("usage: korsctl volume delete NAME")
	}
	name := fs.Arg(0)
	var ok bool
	if err := c.Call("nvx_vol_delete", map[string]any{"name": name}, &ok); err != nil {
		return err
	}
	if !ok {
		return fmt.Errorf("delete returned false")
	}
	if asJSON {
		return printJSON(true)
	}
	fmt.Printf("deleted %s\n", name)
	return nil
}

func nexusList(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("nexus list")
	fs.Parse(args)
	if fs.NArg() != 0 {
		return fmt.Errorf("usage: korsctl nexus list")
	}
	var ns []dataplane.Nexus
	if err := c.Call("nvx_nexus_list", nil, &ns); err != nil {
		return err
	}
	if asJSON {
		return printJSON(ns)
	}
	if len(ns) == 0 {
		fmt.Println("no volumes")
		return nil
	}
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "NAME\tUUID\tSIZE_MB\tPG\tSEGMENT_MB\tTARGETS")
	for _, n := range ns {
		fmt.Fprintf(w, "%s\t%s\t%d\t%d\t%d\t%s\n", n.Name, n.UUID, n.SizeMB, n.PGCount, n.SegmentMB,
			strings.Join(n.Targets, ","))
	}
	return w.Flush()
}

func nexusInfo(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("nexus info")
	fs.Parse(args)
	if fs.NArg() != 1 {
		return fmt.Errorf("usage: korsctl nexus info NAME")
	}
	name := fs.Arg(0)
	var n dataplane.Nexus
	if err := c.Call("nvx_nexus_info", map[string]any{"name": name}, &n); err != nil {
		return err
	}
	if asJSON {
		return printJSON(n)
	}
	kv("name", n.Name)
	kv("uuid", n.UUID)
	kv("id", n.ID)
	kv("size_mb", n.SizeMB)
	kv("snapshot", n.Snapshot)
	kv("read_only", n.ReadOnly)
	kv("segment_mb", n.SegmentMB)
	kv("pg_count", n.PGCount)
	kv("targets", strings.Join(n.Targets, ", "))
	return nil
}

func poolOpen(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("pool open")
	path := fs.String("path", "", "Tier 0 disk or image")
	var data stringList
	fs.Var(&data, "data", "additional pool disk (repeatable)")
	create := fs.Bool("create", false, "initialize a new pool on an already formatted Tier 0 disk")
	ckpt := fs.Uint64("checkpoint-interval-ms", 0, "checkpoint interval (0 = 5 s)")
	allowMissing := fs.Bool("allow-missing", false,
		"open degraded when a data disk is missing (volumes with data on it fail I/O until it is back)")
	fs.Parse(args)
	if fs.NArg() != 0 {
		return fmt.Errorf("unexpected arguments: %s", strings.Join(fs.Args(), " "))
	}
	if *path == "" {
		return fmt.Errorf("--path is required")
	}
	if *create && len(data) != 0 {
		return fmt.Errorf("--create takes only the Tier 0 disk; add data disks afterwards")
	}
	if *ckpt > 1<<32-1 {
		return fmt.Errorf("--checkpoint-interval-ms is too large")
	}
	params := map[string]any{"path": *path}
	if len(data) != 0 {
		params["data_paths"] = []string(data)
	}
	if *create {
		params["create"] = true
	}
	if *ckpt != 0 {
		params["checkpoint_interval_ms"] = *ckpt
	}
	if *allowMissing {
		params["allow_missing"] = true
	}
	var res dataplane.OpenResult
	if err := c.Call("nvx_pool_open", params, &res); err != nil {
		return err
	}
	if asJSON {
		return printJSON(res)
	}
	fmt.Printf("opened pool %s: %d disk(s), generation %d, %d volume(s), %d/%d extents used\n",
		*path, res.Disks, res.Generation, res.Volumes, res.ExtentsUsed, res.ExtentsTotal)
	fmt.Printf("recovery: checkpoint %d, journal blocks %d, records %d, grains rescanned %d, %d ms\n",
		res.Recovery.CheckpointGeneration, res.Recovery.JournalBlocks, res.Recovery.JournalRecords,
		res.Recovery.GrainsRescanned, res.Recovery.MS)
	if res.Recovery.MetadataCopies > 1 {
		fmt.Printf("metadata: mirrored on 2 disks; checkpoint from disk %d, journal from disk %d, %d damaged copies skipped\n",
			res.Recovery.CheckpointDiskID, res.Recovery.JournalDiskID, res.Recovery.MetadataFallbacks)
	}
	if res.Recovery.DisksMissing > 0 {
		fmt.Printf("DEGRADED: %d disk(s) missing (first: disk %d); data on them fails I/O until the pool is opened with them\n",
			res.Recovery.DisksMissing, res.Recovery.MissingDiskID)
	}
	if res.Recovery.DisksFailed > 0 {
		fmt.Printf("DEGRADED: %d disk(s) failed; replace them with korsctl pool replace-disk\n", res.Recovery.DisksFailed)
	}
	return nil
}

func poolAddDisk(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("pool add-disk")
	path := fs.String("path", "", "disk or image to format and add")
	tier := fs.String("tier", "", "media tier: nvme, ssd or hdd")
	label := fs.String("label", "", "optional disk label")
	mirror := fs.Bool("mirror", false, "also keep the second copy of the journal and checkpoints (metadata mirror)")
	fs.Parse(args)
	if fs.NArg() != 0 {
		return fmt.Errorf("unexpected arguments: %s", strings.Join(fs.Args(), " "))
	}
	if *path == "" {
		return fmt.Errorf("--path is required")
	}
	if *tier == "" {
		return fmt.Errorf("--tier is required")
	}
	t, err := normalizeTier(*tier)
	if err != nil {
		return err
	}
	if t == "any" {
		return fmt.Errorf("--tier must be nvme, ssd or hdd")
	}
	params := map[string]any{"path": *path, "tier": t}
	if *mirror {
		params["metadata_mirror"] = true
	}
	if *label != "" {
		params["label"] = *label
	}
	var res dataplane.AddDiskResult
	if err := c.Call("nvx_pool_add_disk", params, &res); err != nil {
		return err
	}
	if asJSON {
		return printJSON(res)
	}
	role := ""
	if res.MetaMirror {
		role = ", metadata mirror"
	}
	fmt.Printf("added disk %d (%s, tier %s%s)\n", res.DiskID, *path, t, role)
	return nil
}

func poolInfo(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("pool info")
	fs.Parse(args)
	if fs.NArg() != 0 {
		return fmt.Errorf("usage: korsctl pool info")
	}
	var p dataplane.Pool
	if err := c.Call("nvx_pool_info", nil, &p); err != nil {
		return err
	}
	if asJSON {
		return printJSON(p)
	}
	fmt.Printf("pool: %s  %d disk(s), generation %d, %d volume(s)\n", p.Path, p.NDisks, p.Generation, p.Volumes)
	fmt.Printf("extents: %d/%d used; slabs: %d/%d used\n", p.ExtentsUsed, p.ExtentsTotal, p.SlabsUsed, p.SlabsTotal)
	fmt.Printf("journal: %d records, %d block writes, %d/%d blocks used; %d checkpoints\n",
		p.JournalRecords, p.JournalBlockWrites, p.JournalUsedBlocks, p.JournalRingBlocks, p.Checkpoints)
	fmt.Printf("dirty marks: %d; grain first writes: %d; crc errors: %d; tier fallbacks: %d\n",
		p.DirtyMarks, p.GrainFirstWrites, p.CRCErrors, p.TierFallbacks)
	fmt.Printf("reads: %d; writes: %d; flushes: %d\n", p.Reads, p.Writes, p.Flushes)
	if p.Unmaps > 0 {
		fmt.Printf("trim: %d calls, %d extents and %d grains freed\n", p.Unmaps, p.UnmapExtents, p.UnmapGrains)
	}
	if p.BgFlattens > 0 || p.FlattenPending > 0 {
		fmt.Printf("flatten: %d in the background, %d pending\n", p.BgFlattens, p.FlattenPending)
	}
	if p.DisksMissing > 0 {
		fmt.Printf("DEGRADED: %d disk(s) missing\n", p.DisksMissing)
	}
	if p.DisksFailed > 0 {
		fmt.Printf("DEGRADED: %d disk(s) failed; replace them with korsctl pool replace-disk\n", p.DisksFailed)
	}
	if p.DrainPending > 0 || p.ExtentsMoved > 0 || p.DrainError != "" {
		fmt.Printf("drain: %d extents moved, %d to go", p.ExtentsMoved, p.DrainPending)
		if p.DrainError != "" {
			fmt.Printf(" (stopped: %s)", p.DrainError)
		}
		fmt.Println()
	}
	if len(p.Disks) == 0 {
		return nil
	}
	fmt.Println()
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "ID\tPATH\tTIER\tTIER0\tSTATE\tLABEL\tEXTENTS\tDATA\tREAD_IO\tWRITE_IO\tFLUSHES")
	for _, d := range p.Disks {
		tier0 := "no"
		if d.MetaMirror {
			tier0 = "mirror"
		} else if d.Tier0 {
			tier0 = "yes"
		}
		fmt.Fprintf(w, "%d\t%s\t%s\t%s\t%s\t%s\t%d/%d\t%d\t%d\t%d\t%d\n", d.DiskID, dash(d.Path), d.Tier, tier0,
			dash(d.State), dash(d.Label), d.ExtentsUsed, d.ExtentsTotal, d.DataExtents, d.ReadIOs, d.WriteIOs, d.Flushes)
	}
	return w.Flush()
}

func diskIDArg(name string, pos []string) (uint32, error) {
	if len(pos) != 1 {
		return 0, fmt.Errorf("usage: korsctl pool %s ID (the disk_id from korsctl pool info)", name)
	}
	id, err := strconv.ParseUint(pos[0], 10, 16)
	if err != nil {
		return 0, fmt.Errorf("bad disk id %q", pos[0])
	}
	return uint32(id), nil
}

func poolDrainDisk(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("pool drain-disk")
	anyTier := fs.Bool("any-tier", false, "let the data move to disks of another tier when its own has no room")
	cancel := fs.Bool("cancel", false, "stop draining (moved extents stay where they are)")
	wait := fs.Duration("wait", 0, "wait this long for the drain to finish (0: do not wait)")
	pos, err := parseAnywhere(fs, args)
	if err != nil {
		return err
	}
	id, err := diskIDArg("drain-disk", pos)
	if err != nil {
		return err
	}
	var res dataplane.DrainResult
	if err := c.Call("nvx_pool_drain_disk", map[string]any{"disk_id": id, "any_tier": *anyTier, "cancel": *cancel}, &res); err != nil {
		return err
	}
	if asJSON && *wait == 0 {
		return printJSON(res)
	}
	if *cancel {
		fmt.Printf("disk %d: no longer draining\n", id)
		return nil
	}
	fmt.Printf("disk %d: draining, %d extents to move\n", id, res.DrainPending)
	deadline := time.Now().Add(*wait)
	for *wait > 0 {
		var p dataplane.Pool
		if err := c.Call("nvx_pool_info", nil, &p); err != nil {
			return err
		}
		for _, d := range p.Disks {
			if d.DiskID != id {
				continue
			}
			switch {
			case d.DataExtents == 0:
				fmt.Printf("disk %d: drained (korsctl pool remove-disk %d)\n", id, id)
				return nil
			case p.DrainError != "":
				return fmt.Errorf("disk %d: drain stopped with %d extents left: %s", id, d.DataExtents, p.DrainError)
			}
		}
		if time.Now().After(deadline) {
			return fmt.Errorf("disk %d: still draining after %s (%d extents to go)", id, *wait, p.DrainPending)
		}
		time.Sleep(500 * time.Millisecond)
	}
	return nil
}

func poolRemoveDisk(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("pool remove-disk")
	noWipe := fs.Bool("no-wipe", false, "keep its superblocks (the disk still looks like a Korslab disk)")
	pos, err := parseAnywhere(fs, args)
	if err != nil {
		return err
	}
	id, err := diskIDArg("remove-disk", pos)
	if err != nil {
		return err
	}
	var res dataplane.RemoveResult
	if err := c.Call("nvx_pool_remove_disk", map[string]any{"disk_id": id, "wipe": !*noWipe}, &res); err != nil {
		return err
	}
	if asJSON {
		return printJSON(res)
	}
	wiped := ""
	if res.Wiped {
		wiped = ", wiped"
	}
	fmt.Printf("removed disk %d (%s%s)\n", res.DiskID, dash(res.Path), wiped)
	return nil
}

func poolMarkDiskFailed(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("pool mark-disk-failed")
	pos, err := parseAnywhere(fs, args)
	if err != nil {
		return err
	}
	id, err := diskIDArg("mark-disk-failed", pos)
	if err != nil {
		return err
	}
	var res dataplane.MarkFailedResult
	if err := c.Call("nvx_pool_mark_disk_failed", map[string]any{"disk_id": id}, &res); err != nil {
		return err
	}
	if asJSON {
		return printJSON(res)
	}
	fmt.Printf("disk %d: marked failed; replace it with korsctl pool replace-disk\n", res.DiskID)
	return nil
}

func poolReplaceDisk(c *dataplane.Client, asJSON bool, args []string) error {
	fs := newFlagSet("pool replace-disk")
	label := fs.String("label", "", "optional label for the new disk")
	path := fs.String("path", "", "new empty disk or image")
	pos, err := parseAnywhere(fs, args)
	if err != nil {
		return err
	}
	id, err := diskIDArg("replace-disk", pos)
	if err != nil {
		return err
	}
	if *path == "" {
		return fmt.Errorf("pool replace-disk needs --path (the new empty disk)")
	}
	params := map[string]any{"disk_id": id, "path": *path, "require_empty": true}
	if *label != "" {
		params["label"] = *label
	}
	var res dataplane.ReplaceResult
	if err := c.Call("nvx_pool_replace_disk", params, &res); err != nil {
		return err
	}
	if asJSON {
		return printJSON(res)
	}
	fmt.Printf("replaced disk %d with %s; the replicated layer rebuilds it\n", res.DiskID, res.Path)
	return nil
}

func volumeKind(v dataplane.Volume) string {
	switch {
	case v.Thick:
		return "thick"
	case v.Snapshot:
		return "snapshot"
	case v.OriginID != 0:
		return "clone"
	default:
		return "volume"
	}
}

func volumeOrigin(v dataplane.Volume) string {
	if v.Origin != "" {
		return v.Origin
	}
	if v.OriginID != 0 {
		return fmt.Sprintf("#%d", v.OriginID)
	}
	return "-"
}

func normalizeTier(s string) (string, error) {
	t := strings.ToLower(strings.TrimSpace(s))
	switch t {
	case "nvme", "ssd", "hdd":
		return t, nil
	case "", "any":
		return "any", nil
	default:
		return "", fmt.Errorf("bad tier %q (nvme, ssd, hdd or any)", s)
	}
}

func kv(label string, value any) {
	fmt.Printf("%-14s %v\n", label+":", value)
}

func printJSON(v any) error {
	enc := json.NewEncoder(os.Stdout)
	enc.SetIndent("", "  ")
	return enc.Encode(v)
}

type stringList []string

func (s *stringList) String() string { return strings.Join(*s, ",") }

func (s *stringList) Set(v string) error {
	*s = append(*s, v)
	return nil
}
