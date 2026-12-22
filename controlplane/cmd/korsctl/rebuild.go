package main

import (
	"context"
	"fmt"
	"os"
	"sort"
	"text/tabwriter"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/schema"
)

// rebuildList prints every rebuild in the cluster (Phase 3.2), then the total rate and
// the rebuilds per target node.
func rebuildList(ctx context.Context, c *cluster.Client, asJSON bool) error {
	recs, err := c.ListRebuilds(ctx, "")
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(recs)
	}
	if len(recs) == 0 {
		fmt.Println("no rebuilds")
		return nil
	}
	printRebuilds(recs, true)
	type agg struct {
		n, running int
		bps        uint64
	}
	per := map[string]*agg{}
	var total uint64
	for _, r := range recs {
		a := per[r.Node]
		if a == nil {
			a = &agg{}
			per[r.Node] = a
		}
		a.n++
		if r.Running {
			a.running++
		}
		a.bps += r.BytesPerSec
		total += r.BytesPerSec
	}
	nodes := make([]string, 0, len(per))
	for n := range per {
		nodes = append(nodes, n)
	}
	sort.Strings(nodes)
	fmt.Printf("\n%d rebuild(s) onto %d node(s), %s in total\n", len(recs), len(nodes), formatRate(total))
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "TARGET\tREBUILDS\tRUNNING\tRATE")
	for _, n := range nodes {
		fmt.Fprintf(w, "%s\t%d\t%d\t%s\n", n, per[n].n, per[n].running, formatRate(per[n].bps))
	}
	return w.Flush()
}

func printRebuilds(recs []schema.Rebuild, withVolume bool) {
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	if withVolume {
		fmt.Fprint(w, "VOLUME\t")
	}
	fmt.Fprintln(w, "PG\tMEMBER\tTARGET\tSTATE\tDONE\tCOPIED\tRATE\tTIME_LEFT")
	for _, r := range recs {
		if withVolume {
			fmt.Fprintf(w, "%s\t", r.Volume)
		}
		state := "queued"
		if r.Running {
			state = "copying"
		}
		fmt.Fprintf(w, "%d\t%d\t%s\t%s\t%s\t%d MiB\t%s\t%s\n", r.PG, r.Member, r.Node, state, percentDone(r),
			r.WrittenBytes>>20, formatRate(r.BytesPerSec), timeLeft(r))
	}
	w.Flush()
}

func percentDone(r schema.Rebuild) string {
	if r.TotalBytes == 0 {
		return "-"
	}
	done := r.TotalBytes - min(r.LeftBytes, r.TotalBytes)
	return fmt.Sprintf("%d%%", done*100/r.TotalBytes)
}

func formatRate(bps uint64) string {
	return fmt.Sprintf("%.1f MB/s", float64(bps)/1e6)
}

func timeLeft(r schema.Rebuild) string {
	if r.BytesPerSec == 0 || r.LeftBytes == 0 {
		return "-"
	}
	return (time.Duration(r.LeftBytes/r.BytesPerSec) * time.Second).String()
}
