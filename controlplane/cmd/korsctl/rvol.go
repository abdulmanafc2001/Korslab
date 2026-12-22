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
	return cluster.CreateVolumeOpts{Name: *name, SizeBytes: bytes, Replicas: *replicas,
		NexusNode: *nexus, QoS: schema.QoS{MaxIOPS: *maxIOPS, MaxBytesPerSec: bps, BurstIOPS: *burst},
		Encrypted: *encrypted}, nil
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

// inSyncSummary is "3/3" when every PG has every member in sync, else the smallest
// count over the PGs ("2/3").
func inSyncSummary(s cluster.VolumeState) string {
	low := len(s.Members)
	for _, p := range s.PGs {
		low = min(low, len(p.InSync))
	}
	return fmt.Sprintf("%d/%d", low, len(s.Members))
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
	shard := map[uint32]schema.Shard{}
	for _, sh := range s.Shards {
		shard[sh.ID] = sh
	}
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "\nMEMBER\tNODE\tSHARD\tIN_SYNC_PGS\tTRID")
	for _, m := range s.Members {
		n := 0
		for _, p := range s.PGs {
			if slices.Contains(p.InSync, m.ID) {
				n++
			}
		}
		sh, ok := shard[m.ID]
		state := "missing"
		if ok && sh.Ready {
			state = "ready"
		}
		fmt.Fprintf(w, "%d\t%s\t%s\t%d/%d\t%s\n", m.ID, m.Node, state, n, len(s.PGs), dash(sh.Trid))
	}
	w.Flush()
	fmt.Println("\nPG  IN_SYNC  EPOCH")
	for pg, p := range s.PGs {
		ids := make([]string, len(p.InSync))
		for i, id := range p.InSync {
			ids[i] = fmt.Sprint(id)
		}
		fmt.Printf("%-3d {%s}  %d\n", pg, strings.Join(ids, ","), p.Epoch)
	}
	return nil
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
