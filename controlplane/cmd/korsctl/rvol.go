package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"slices"
	"strings"
	"text/tabwriter"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/schema"
)

// Replicated volumes: records in etcd, built by the agents (internal/agent).

func parseRvolCreate(args []string) (cluster.CreateVolumeOpts, error) {
	fs := flag.NewFlagSet("rvol create", flag.ContinueOnError)
	name := fs.String("name", "", "volume name")
	size := fs.String("size", "", "size, e.g. 100GiB")
	replicas := fs.Int("replicas", 3, "copies")
	nexus := fs.String("nexus", "", "node that runs the Nexus (default: the first placed member)")
	maxIOPS := fs.Uint64("max-iops", 0, "volume IOPS limit (0 = unlimited)")
	maxBW := fs.Uint64("max-bw-mbps", 0, "volume bandwidth limit in MB/s (0 = unlimited)")
	burst := fs.Uint64("burst-iops", 0, "IOPS burst bucket depth (0 = one second of --max-iops)")
	encrypted := fs.Bool("encrypted", false, "encrypt data at rest (requires --kek-file on create)")
	snapshot := fs.String("snapshot", "", "restore this snapshot (name or uuid)")
	pgCount := fs.Uint("pg-count", 0, "placement groups, striped over the nodes (default: 1 per 64 GiB; up to 256)")
	nfs := fs.Bool("nfs", false, "shared (RWX) volume served over NFS by a gateway on its Nexus node")
	fsType := fs.String("fs", "", "file system of a shared volume: ext4 (default) or xfs")
	if err := fs.Parse(args); err != nil {
		return cluster.CreateVolumeOpts{}, err
	}
	if *name == "" || *size == "" {
		return cluster.CreateVolumeOpts{}, fmt.Errorf("rvol create needs --name and --size")
	}
	bytes, err := parseSize(*size)
	if err != nil {
		return cluster.CreateVolumeOpts{}, err
	}
	bps, err := mbpsToBytes(*maxBW)
	if err != nil {
		return cluster.CreateVolumeOpts{}, err
	}
	o := cluster.CreateVolumeOpts{Name: *name, SizeBytes: bytes, Replicas: *replicas,
		NexusNode: *nexus, QoS: schema.QoS{MaxIOPS: *maxIOPS, MaxBytesPerSec: bps, BurstIOPS: *burst},
		Encrypted: *encrypted, PGCount: uint32(*pgCount), SourceSnapshot: *snapshot}
	if *fsType != "" && !*nfs {
		return cluster.CreateVolumeOpts{}, fmt.Errorf("--fs needs --nfs")
	}
	if *nfs {
		o.NFS = &cluster.NFSOpts{FSType: *fsType}
	}
	return o, nil
}

func rvolCreate(ctx context.Context, c *cluster.Client, asJSON bool, args []string) error {
	opts, err := parseRvolCreate(args)
	if err != nil {
		return err
	}
	v, err := c.CreateVolume(ctx, opts)
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(v)
	}
	fmt.Printf("volume %s (%s): %d MiB, %d PG(s), nexus on %s\n", v.Name, v.UUID, v.SizeBytes>>20, v.PGCount,
		v.NexusNode)
	for _, m := range v.Members {
		fmt.Printf("  member %d on %s\n", m.ID, m.Node)
	}
	if v.QoS() != (schema.QoS{}) {
		fmt.Printf("  qos: %s\n", formatQoS(v.QoS()))
	}
	if v.Encrypted {
		fmt.Printf("  encrypted: lineage %s\n", v.LineageID)
	}
	if v.Degraded {
		fmt.Println("  PLACEMENT_DEGRADED: fewer racks than replicas")
	}
	if v.NFS != nil {
		fmt.Printf("  shared over NFS: %s, port %d; the gateway starts on %s (korsctl nfs list)\n",
			v.NFS.FSType, v.NFS.Port, v.NexusNode)
	}
	return nil
}

func mbpsToBytes(mbps uint64) (uint64, error) {
	if mbps > ^uint64(0)/1000000 {
		return 0, fmt.Errorf("bandwidth %d MB/s is too large", mbps)
	}
	return mbps * 1000000, nil
}

func formatQoS(q schema.QoS) string {
	if q == (schema.QoS{}) {
		return "unlimited"
	}
	return fmt.Sprintf("max_iops=%d max_bw_mbps=%d burst_iops=%d", q.MaxIOPS, q.MaxBytesPerSec/1000000, q.BurstIOPS)
}

func rvolQoS(ctx context.Context, c *cluster.Client, asJSON bool, args []string) error {
	if len(args) < 1 {
		return fmt.Errorf("rvol qos needs a name or uuid")
	}
	name := args[0]
	fs := flag.NewFlagSet("rvol qos", flag.ContinueOnError)
	maxIOPS := fs.Uint64("max-iops", 0, "IOPS limit (0 = unlimited)")
	maxBW := fs.Uint64("max-bw-mbps", 0, "bandwidth limit in MB/s (0 = unlimited)")
	burst := fs.Uint64("burst-iops", 0, "IOPS burst bucket depth (0 = one second of --max-iops)")
	if err := fs.Parse(args[1:]); err != nil {
		return err
	}
	if len(fs.Args()) != 0 {
		return fmt.Errorf("rvol qos: unexpected arguments %v", fs.Args())
	}
	s, err := c.GetVolume(ctx, name)
	if err != nil {
		return err
	}
	q := s.QoS()
	set := map[string]bool{}
	fs.Visit(func(f *flag.Flag) { set[f.Name] = true })
	if set["max-iops"] {
		q.MaxIOPS = *maxIOPS
	}
	if set["max-bw-mbps"] {
		q.MaxBytesPerSec, err = mbpsToBytes(*maxBW)
		if err != nil {
			return err
		}
	}
	if set["burst-iops"] {
		q.BurstIOPS = *burst
	}
	if len(set) == 0 {
		if asJSON {
			return printJSON(q)
		}
		fmt.Printf("volume %s: qos %s\n", s.Name, formatQoS(q))
		return nil
	}
	v, err := c.SetVolumeQoS(ctx, s.UUID, q)
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(v)
	}
	fmt.Printf("volume %s: qos %s\n", v.Name, formatQoS(v.QoS()))
	return nil
}

func rvolLease(ctx context.Context, c *cluster.Client, asJSON bool, args []string) error {
	if len(args) != 1 {
		return fmt.Errorf("rvol lease needs a name or uuid")
	}
	l, ok, err := c.GetQoSLease(ctx, args[0])
	if err != nil {
		return err
	}
	if !ok {
		return fmt.Errorf("volume %s: no QoS lease", args[0])
	}
	if asJSON {
		return printJSON(l)
	}
	fmt.Printf("volume %s: qos lease on %s, generation %d, epoch %d, %s\n", l.VolumeUUID, l.Node,
		l.Generation, l.Epoch, formatQoS(l.QoS))
	fmt.Printf("  renewed %s, expires %s (lease id %d)\n", l.Renewed.Local().Format(time.RFC3339),
		l.Expires.Local().Format(time.RFC3339), l.LeaseID)
	return nil
}

func rvolList(ctx context.Context, c *cluster.Client, asJSON bool) error {
	vols, err := c.ListVolumes(ctx)
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(vols)
	}
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "NAME\tSIZE_MB\tREPLICAS\tSTATE\tGEN\tNEXUS\tIN_SYNC\tUUID")
	for _, v := range vols {
		s, err := c.GetVolume(ctx, v.UUID)
		inSync := "-"
		if err == nil {
			inSync = inSyncSummary(s)
		}
		fmt.Fprintf(w, "%s\t%d\t%d\t%s\t%d\t%s\t%s\t%s\n", v.Name, v.SizeBytes>>20, v.Replicas, v.State,
			v.Generation, v.NexusNode, inSync, v.UUID)
	}
	return w.Flush()
}

// inSyncSummary is "3/3" when every PG has all its members in sync, else the PG with
// the fewest in-sync members ("2/3"). With striping each PG has its own members.
func inSyncSummary(s cluster.VolumeState) string {
	low, of := -1, 0
	for i := range s.PGs {
		in, all := len(s.PGs[i].InSync), len(s.PGMembers(&s.PGs[i]))
		if low < 0 || in*max(of, 1) < low*max(all, 1) {
			low, of = in, all
		}
	}
	if low < 0 {
		return "-"
	}
	return fmt.Sprintf("%d/%d", low, of)
}

func rvolInfo(ctx context.Context, c *cluster.Client, asJSON bool, args []string) error {
	if len(args) != 1 {
		return fmt.Errorf("rvol info needs a name or uuid")
	}
	s, err := c.GetVolume(ctx, args[0])
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(s)
	}
	fmt.Printf("volume %s (%s)\n  size %d MiB, %d PG(s), %d replicas, state %s, generation %d, nexus on %s\n",
		s.Name, s.UUID, s.SizeBytes>>20, s.PGCount, s.Replicas, s.State, s.Generation, s.NexusNode)
	if s.QoS() != (schema.QoS{}) {
		fmt.Printf("  qos %s\n", formatQoS(s.QoS()))
	}
	if s.Encrypted {
		fmt.Printf("  encrypted: lineage %s\n", s.LineageID)
	} else {
		fmt.Println("  encryption: none")
	}
	if s.NFS != nil {
		fmt.Printf("  shared over NFS: %s, port %d, formatted %t\n", s.NFS.FSType, s.NFS.Port, s.NFS.Formatted)
		if g, ok, err := c.GetNFSGateway(ctx, s.UUID); err == nil && ok {
			fmt.Printf("  gateway: %s on %s (generation %d) since %s%s\n", g.State, g.Node, g.Generation,
				g.Since.Format(time.RFC3339), gwErr(g))
			fmt.Printf("  clients mount %s:%s (NFSv4.1)\n", g.Addr, schema.NFSPseudoPath)
		} else {
			fmt.Println("  gateway: not started yet")
		}
	}
	shard := map[uint32]schema.Shard{}
	for _, sh := range s.Shards {
		shard[sh.ID] = sh
	}
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "\nMEMBER\tNODE\tSHARD\tIN_SYNC_PGS\tTRID")
	for _, m := range s.Members {
		n, of := 0, 0
		for i := range s.PGs {
			if slices.Contains(s.PGs[i].InSync, m.ID) {
				n++
			}
			if slices.Contains(s.PGMembers(&s.PGs[i]), m.ID) {
				of++
			}
		}
		sh, ok := shard[m.ID]
		state := "missing"
		if ok && sh.Ready {
			state = "ready"
		}
		fmt.Fprintf(w, "%d\t%s\t%s\t%d/%d\t%s\n", m.ID, m.Node, state, n, of, dash(sh.Trid))
	}
	w.Flush()
	fmt.Println("\nPG  MEMBERS  IN_SYNC  EPOCH")
	for pg := range s.PGs {
		fmt.Printf("%-3d {%s}  {%s}  %d\n", pg, joinIDs(s.PGMembers(&s.PGs[pg])), joinIDs(s.PGs[pg].InSync), s.PGs[pg].Epoch)
	}
	recs, err := c.ListRebuilds(ctx, s.UUID)
	if err != nil {
		return err
	}
	if len(recs) > 0 {
		fmt.Println("\nREBUILDS")
		printRebuilds(recs, false)
	}
	return nil
}

func joinIDs(ids []uint32) string {
	parts := make([]string, len(ids))
	for i, id := range ids {
		parts[i] = fmt.Sprint(id)
	}
	return strings.Join(parts, ",")
}

func rvolDelete(ctx context.Context, c *cluster.Client, args []string) error {
	if len(args) != 1 {
		return fmt.Errorf("rvol delete needs a name or uuid")
	}
	v, err := c.DeleteVolume(ctx, args[0])
	if err != nil {
		return err
	}
	fmt.Printf("volume %s: deleting (the agents remove its shards and Nexus)\n", v.Name)
	return nil
}

func rvolMove(ctx context.Context, c *cluster.Client, args []string) error {
	fs := flag.NewFlagSet("rvol move", flag.ContinueOnError)
	to := fs.String("to", "", "node that takes the Nexus over")
	if len(args) < 1 {
		return fmt.Errorf("rvol move needs a name or uuid and --to NODE")
	}
	if err := fs.Parse(args[1:]); err != nil {
		return err
	}
	if *to == "" {
		return fmt.Errorf("rvol move needs --to NODE")
	}
	v, err := c.MoveNexus(ctx, args[0], *to)
	if err != nil {
		return err
	}
	fmt.Printf("volume %s: nexus on %s, generation %d (the old Nexus is fenced)\n", v.Name, v.NexusNode, v.Generation)
	return nil
}

func rvolExpand(ctx context.Context, c *cluster.Client, asJSON bool, args []string) error {
	if len(args) != 2 {
		return fmt.Errorf("rvol expand needs a name or uuid and a size")
	}
	size, err := parseSize(args[1])
	if err != nil {
		return err
	}
	v, err := c.ExpandVolume(ctx, args[0], size)
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(v)
	}
	fmt.Printf("volume %s: %d MiB, %d PG(s) (the Nexus agent grows the shards and the Nexus)\n",
		v.Name, v.SizeBytes>>20, v.PGCount)
	return nil
}

func rvolSnapshot(_ context.Context, c *cluster.Client, asJSON bool, args []string) error {
	fs := flag.NewFlagSet("rvol snapshot", flag.ContinueOnError)
	vol := fs.String("volume", "", "source volume (name or uuid)")
	name := fs.String("name", "", "snapshot name")
	wait := fs.Duration("wait", 2*time.Minute, "wait this long for the snapshot to be ready (0: do not wait)")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if *vol == "" || *name == "" {
		return fmt.Errorf("rvol snapshot needs --volume and --name")
	}
	// The command's usual 10 s deadline would cut --wait short: a snapshot with a stalled
	// member takes up to the owner's member timeout (45 s) before it is ready, degraded.
	ctx, cancel := context.WithTimeout(context.Background(), *wait+10*time.Second)
	defer cancel()
	snap, err := c.CreateSnapshot(ctx, cluster.CreateSnapshotOpts{Name: *name, SourceRef: *vol})
	if err != nil {
		return err
	}
	deadline := time.Now().Add(*wait)
	for *wait > 0 && snap.State == schema.SnapshotCreating {
		if time.Now().After(deadline) {
			return fmt.Errorf("snapshot %s still %s after %s", snap.Name, snap.State, *wait)
		}
		time.Sleep(200 * time.Millisecond)
		st, err := c.GetSnapshot(ctx, snap.UUID)
		if err != nil {
			return err
		}
		snap = st.Snapshot
	}
	if snap.State == schema.SnapshotFailed {
		return fmt.Errorf("snapshot %s failed: %s", snap.Name, snap.Error)
	}
	if asJSON {
		return printJSON(snap)
	}
	fmt.Printf("snapshot %s (%s) of %s: %s, %d PG(s) over %d member(s)\n", snap.Name, snap.UUID, *vol, snap.State,
		snap.PGCount, len(snap.Members))
	if snap.Degraded {
		var left []string
		for _, m := range snap.Cleanup {
			left = append(left, m.Node)
		}
		fmt.Printf("  degraded: fewer copies than in sync at the barrier; left out: %s\n", strings.Join(left, ", "))
	}
	return nil
}

func rvolSnapshotDelete(ctx context.Context, c *cluster.Client, args []string) error {
	if len(args) != 1 {
		return fmt.Errorf("usage: korsctl rvol snapshot-delete NAME|UUID")
	}
	snap, err := c.DeleteSnapshot(ctx, args[0])
	if err != nil {
		return err
	}
	fmt.Printf("snapshot %s (%s) %s\n", snap.Name, snap.UUID, snap.State)
	return nil
}

func gwErr(g schema.NFSGateway) string {
	if g.Error == "" {
		return ""
	}
	return ": " + g.Error
}

// nfsRow is one shared volume in `korsctl nfs list`.
type nfsRow struct {
	Volume    string             `json:"volume"`
	UUID      string             `json:"uuid"`
	FSType    string             `json:"fs_type"`
	Port      int                `json:"port"`
	Formatted bool               `json:"formatted"`
	NexusNode string             `json:"nexus_node"`
	Gateway   *schema.NFSGateway `json:"gateway,omitempty"`
}

func nfsList(ctx context.Context, c *cluster.Client, asJSON bool) error {
	vols, err := c.ListVolumes(ctx)
	if err != nil {
		return err
	}
	gws, err := c.ListNFSGateways(ctx)
	if err != nil {
		return err
	}
	rows := []nfsRow{}
	for _, v := range vols {
		if v.NFS == nil {
			continue
		}
		r := nfsRow{Volume: v.Name, UUID: v.UUID, FSType: v.NFS.FSType, Port: v.NFS.Port,
			Formatted: v.NFS.Formatted, NexusNode: v.NexusNode}
		if g, ok := gws[v.UUID]; ok {
			r.Gateway = &g
		}
		rows = append(rows, r)
	}
	if asJSON {
		return printJSON(rows)
	}
	if len(rows) == 0 {
		fmt.Println("no shared volumes")
		return nil
	}
	tw := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(tw, "VOLUME\tFS\tGATEWAY\tSTATE\tADDRESS\tSINCE")
	defer fmt.Printf("clients mount <ADDRESS>%s over NFSv4.1 (the port is part of ADDRESS)\n", schema.NFSPseudoPath)
	for _, r := range rows {
		node, state, addr, since := r.NexusNode, "not started", "-", "-"
		if g := r.Gateway; g != nil {
			node, state, addr, since = g.Node, g.State, g.Addr, g.Since.Format(time.RFC3339)
			if g.Node != r.NexusNode {
				state = "moving to " + r.NexusNode
			}
			state += gwErr(*g)
		}
		fmt.Fprintf(tw, "%s\t%s\t%s\t%s\t%s\t%s\n", r.Volume, r.FSType, node, state, addr, since)
	}
	return tw.Flush()
}
