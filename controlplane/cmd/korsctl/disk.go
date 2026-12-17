package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"text/tabwriter"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/disks"
	"korslab/controlplane/internal/schema"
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
	case c.Korslab:
		fmt.Printf("%s: Korslab pool disk (pool %s, disk %d, tier %d)\n", args[0], c.PoolUUID, c.DiskID, c.Tier)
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

// parseAnywhere parses flags that may come before, between or after the positional
// arguments (flag stops at the first non-flag) and returns the positional ones.
func parseAnywhere(fs *flag.FlagSet, args []string) ([]string, error) {
	var pos []string
	for {
		if err := fs.Parse(args); err != nil {
			return nil, err
		}
		if fs.NArg() == 0 {
			return pos, nil
		}
		pos = append(pos, fs.Arg(0))
		args = fs.Args()[1:]
	}
}

// diskRemove asks a node's agent to drain one of its pool's disks and remove it, and
// follows the drain.
func diskRemove(c *cluster.Client, args []string) error {
	fs := flag.NewFlagSet("disk remove", flag.ContinueOnError)
	wait := fs.Duration("wait", 30*time.Minute, "wait this long for the drain and removal (0: do not wait)")
	anyTier := fs.Bool("any-tier", false, "let the data move to disks of another tier when its own has no room")
	pos, err := parseAnywhere(fs, args)
	if err != nil {
		return err
	}
	if len(pos) != 2 {
		return fmt.Errorf("disk remove needs NODE and DISK-ID (see korsctl disk list --json)")
	}
	node, id := pos[0], pos[1]
	rctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	err = c.RequestDiskRemove(rctx, node, id, *anyTier)
	cancel()
	if err != nil {
		return err
	}
	fmt.Printf("disk %s on %s: removal requested\n", id, node)
	if *wait == 0 {
		return nil
	}
	last := ""
	deadline := time.Now().Add(*wait)
	for time.Now().Before(deadline) {
		time.Sleep(time.Second)
		wctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		reqs, err := c.ListDiskClaims(wctx, node)
		cancel()
		if err != nil {
			continue
		}
		r, pending := reqs[id]
		switch {
		case !pending:
			fmt.Printf("disk %s on %s: removed and wiped; its data is on the pool's other disks\n", id, node)
			return nil
		case r.Error != "":
			return fmt.Errorf("disk %s on %s was not removed: %s", id, node, r.Error)
		case r.Progress != "" && r.Progress != last:
			last = r.Progress
			fmt.Printf("disk %s on %s: %s\n", id, node, r.Progress)
		}
	}
	return fmt.Errorf("disk %s on %s: not removed within %s (still draining? korsctl disk list)", id, node, *wait)
}

// diskReplace asks a node's agent to put an empty disk into a failed member's slot and
// waits for the replacement (the replicated volume layer rebuilds it afterwards).
func diskReplace(ctx context.Context, c *cluster.Client, args []string) error {
	fs := flag.NewFlagSet("disk replace", flag.ContinueOnError)
	wait := fs.Duration("wait", 2*time.Minute, "wait this long for the agent (0: do not wait)")
	pos, err := parseAnywhere(fs, args)
	if err != nil {
		return err
	}
	if len(pos) != 3 {
		return fmt.Errorf("disk replace needs NODE, FAILED-DISK-ID and NEW-DISK-ID (see korsctl disk list)")
	}
	node, oldID, newID := pos[0], pos[1], pos[2]
	if err := c.RequestDiskReplace(ctx, node, oldID, newID); err != nil {
		return err
	}
	fmt.Printf("disk %s on %s: replacement of %s requested\n", newID, node, oldID)
	if *wait == 0 {
		return nil
	}
	deadline := time.Now().Add(*wait)
	for time.Now().Before(deadline) {
		time.Sleep(500 * time.Millisecond)
		wctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		reqs, err := c.ListDiskClaims(wctx, node)
		ds, err2 := c.ListDisks(wctx, node)
		cancel()
		if err != nil || err2 != nil {
			continue
		}
		if r, ok := reqs[newID]; ok && r.Error != "" {
			return fmt.Errorf("disk %s on %s was not replaced: %s", newID, node, r.Error)
		}
		for _, d := range ds {
			if _, pending := reqs[newID]; d.ID == newID && !pending && d.State == schema.DiskMember {
				fmt.Printf("disk %s on %s: replaced %s (%s)\n", newID, node, oldID, d.Reason)
				return nil
			}
		}
	}
	return fmt.Errorf("disk %s on %s: replacement not done within %s (is the agent running?)", newID, node, *wait)
}

// diskAdd asks a node's agent to add one eligible disk to its pool and waits for it.
func diskAdd(ctx context.Context, c *cluster.Client, args []string) error {
	fs := flag.NewFlagSet("disk add", flag.ContinueOnError)
	wait := fs.Duration("wait", 2*time.Minute, "wait this long for the agent (0: do not wait)")
	pos, err := parseAnywhere(fs, args)
	if err != nil {
		return err
	}
	if len(pos) != 2 {
		return fmt.Errorf("disk add needs NODE and DISK-ID (see korsctl disk list --json)")
	}
	node, id := pos[0], pos[1]
	if err := c.RequestDiskClaim(ctx, node, id); err != nil {
		return err
	}
	fmt.Printf("disk %s on %s: requested\n", id, node)
	if *wait == 0 {
		return nil
	}
	deadline := time.Now().Add(*wait)
	for time.Now().Before(deadline) {
		time.Sleep(500 * time.Millisecond)
		wctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		reqs, err := c.ListDiskClaims(wctx, node)
		ds, err2 := c.ListDisks(wctx, node)
		cancel()
		if err != nil || err2 != nil {
			continue
		}
		if r, ok := reqs[id]; ok && r.Error != "" {
			return fmt.Errorf("disk %s on %s was not added: %s", id, node, r.Error)
		}
		for _, d := range ds {
			if _, pending := reqs[id]; d.ID == id && !pending && d.State == schema.DiskMember {
				fmt.Printf("disk %s on %s: added (%s)\n", id, node, d.Reason)
				return nil
			}
		}
	}
	return fmt.Errorf("disk %s on %s: no answer from the agent within %s (is it running with --disk-claim?)", id, node, *wait)
}
