package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"text/tabwriter"

	"nuvex/controlplane/internal/cluster"
	"nuvex/controlplane/internal/disks"
)

// Disk inventory (Phase 2 M4.5): what each agent found, from etcd.

func diskList(ctx context.Context, c *cluster.Client, asJSON bool, args []string) error {
	fs := flag.NewFlagSet("disk list", flag.ContinueOnError)
	node := fs.String("node", "", "only this node")
	if err := fs.Parse(args); err != nil {
		return err
	}
	ds, err := c.ListDisks(ctx, *node)
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(ds)
	}
	tw := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(tw, "NODE\tDEVICE\tTIER\tSIZE\tMODEL\tSERIAL\tSTATE\tREASON")
	for _, d := range ds {
		fmt.Fprintf(tw, "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", d.Node, d.Path, d.Tier, human(d.SizeBytes),
			dash(d.Model), dash(d.Serial), d.State, d.Reason)
	}
	return tw.Flush()
}

// diskProbe runs the content check on one device or image on this machine. It only
// reads (the first and last MiB), so it is safe on any disk.
func diskProbe(args []string) error {
	if len(args) != 1 {
		return fmt.Errorf("disk probe needs one device or image path")
	}
	f, err := os.Open(args[0])
	if err != nil {
		return err
	}
	defer f.Close()
	size, err := f.Seek(0, 2)
	if err != nil {
		return err
	}
	c, err := disks.Probe(f, size)
	if err != nil {
		return err
	}
	switch {
	case c.Nuvex:
		fmt.Printf("%s: Nuvex pool disk (pool %s, disk %d, tier %d)\n", args[0], c.PoolUUID, c.DiskID, c.Tier)
	case c.Empty:
		fmt.Printf("%s: empty (%s): eligible\n", args[0], human(uint64(size)))
	default:
		fmt.Printf("%s: not empty: %s\n", args[0], c.What)
		os.Exit(1)
	}
	return nil
}

func human(b uint64) string {
	switch {
	case b >= 1<<40:
		return fmt.Sprintf("%.1fTiB", float64(b)/(1<<40))
	case b >= 1<<30:
		return fmt.Sprintf("%.1fGiB", float64(b)/(1<<30))
	default:
		return fmt.Sprintf("%dMiB", b>>20)
	}
}
