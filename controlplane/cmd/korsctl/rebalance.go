package main

import (
	"context"
	"flag"
	"fmt"
	"strconv"
	"strings"
	"text/tabwriter"

	"korslab/controlplane/internal/cluster"
)

// rebalanceStatus prints the rebalancer's plan (Phase 3.3): moves running and waiting,
// with the reason each waiting one cannot start yet.
// --max-moving should match the agents' --rebalance-max-moving.
func rebalanceStatus(ctx context.Context, c *cluster.Client, asJSON bool, args []string) error {
	fs := flag.NewFlagSet("rebalance status", flag.ContinueOnError)
	frac := fs.Float64("max-moving", cluster.DefaultMaxMovingFraction, "the agents' --rebalance-max-moving")
	if err := fs.Parse(args); err != nil {
		return err
	}
	st, err := c.PlanRebalance(ctx, cluster.RebalanceOpts{MaxMovingFraction: *frac})
	if err != nil {
		return err
	}
	if asJSON {
		return printJSON(st)
	}
	fmt.Print(formatRebalance(st))
	return nil
}

func formatRebalance(st cluster.RebalanceStatus) string {
	buf := &strings.Builder{}
	running, waiting := 0, 0
	for _, m := range st.Moves {
		if m.Running {
			running++
		} else {
			waiting++
		}
	}
	if len(st.Moves) == 0 {
		fmt.Fprintln(buf, "balanced: every PG is on its placement nodes")
	} else {
		w := tabwriter.NewWriter(buf, 0, 4, 2, ' ', 0)
		fmt.Fprintln(w, "VOLUME\tPG\tFROM\tTO\tREASON\tSTATE")
		for _, m := range st.Moves {
			state := "running"
			if !m.Running {
				state = "waiting"
				if m.Blocked != "" {
					state += ": " + m.Blocked
				}
			}
			fmt.Fprintf(w, "%s\t%d\t%s\t%s\t%s\t%s\n", m.Volume, m.PG, dash(m.From), dash(m.To), m.Reason, state)
		}
		w.Flush()
		fmt.Fprintf(buf, "\n%d move(s) running, %d waiting; %d of %d PGs moving (limit %d)\n",
			running, waiting, st.Moving, st.TotalPGs, st.MaxMoving)
	}
	for _, v := range st.NexusOnDrained {
		fmt.Fprintf(buf, "volume %s: its Nexus still runs on a drained node (attached; move it with korsctl rvol move)\n", v)
	}
	return buf.String()
}

// nodeWeight sets or resets a node's placement weight override.
func nodeWeight(ctx context.Context, c *cluster.Client, args []string) error {
	if len(args) != 2 {
		return fmt.Errorf("usage: korsctl node weight <id> <TB|reset>")
	}
	if args[1] == "reset" {
		if err := c.SetWeight(ctx, args[0], nil); err != nil {
			return err
		}
		fmt.Printf("node %s: weight override removed\n", args[0])
		return nil
	}
	w, err := strconv.ParseFloat(args[1], 64)
	if err != nil || w < 0 {
		return fmt.Errorf("weight %q: want a number of TB >= 0, or reset", args[1])
	}
	if err := c.SetWeight(ctx, args[0], &w); err != nil {
		return err
	}
	fmt.Printf("node %s: weight %g TB (the rebalancer moves PGs to match)\n", args[0], w)
	return nil
}
