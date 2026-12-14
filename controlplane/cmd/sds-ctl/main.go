// sds-ctl is the operator CLI.
//
//	sds-ctl node list
//	sds-ctl node drain|undrain|remove <id>
//	sds-ctl placement show --size 1TiB [--replicas 3] [--volume <uuid>]
package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"strconv"
	"strings"
	"text/tabwriter"
	"time"

	"sds/controlplane/internal/cluster"
	"sds/controlplane/internal/placement"
	"sds/controlplane/internal/schema"
)

const usage = `usage: sds-ctl [--etcd host:port,...] <command>

commands:
  node list                    show nodes, liveness and placement weight
  node drain <id>              stop placing new data on a node (admin out)
  node undrain <id>            allow placements again (admin in)
  node remove <id>             delete a stopped node's record
  placement show --size SIZE   show how a volume would be spread (dry run)
           [--replicas N] [--volume UUID]
`

func main() {
	endpoints := flag.String("etcd", envOr("SDS_ETCD", "127.0.0.1:2379"), "comma-separated etcd endpoints")
	flag.Usage = func() { fmt.Fprint(os.Stderr, usage) }
	flag.Parse()
	args := flag.Args()
	if len(args) < 2 {
		flag.Usage()
		os.Exit(2)
	}
	c, err := cluster.Dial(strings.Split(*endpoints, ","), 5*time.Second)
	if err != nil {
		fail(err)
	}
	defer c.Close()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	switch args[0] + " " + args[1] {
	case "node list":
		err = nodeList(ctx, c)
	case "node drain", "node undrain", "node remove":
		if len(args) != 3 {
			fail(fmt.Errorf("%s needs a node id", args[1]))
		}
		switch args[1] {
		case "drain":
			err = c.SetAdmin(ctx, args[2], schema.AdminOut)
		case "undrain":
			err = c.SetAdmin(ctx, args[2], schema.AdminIn)
		default:
			err = c.RemoveNode(ctx, args[2])
		}
		if err == nil {
			fmt.Printf("node %s: %s ok\n", args[2], args[1])
		}
	case "placement show":
		err = placementShow(ctx, c, args[2:])
	default:
		flag.Usage()
		os.Exit(2)
	}
	if err != nil {
		fail(err)
	}
}

func nodeList(ctx context.Context, c *cluster.Client) error {
	nodes, err := c.ListNodes(ctx)
	if err != nil {
		return err
	}
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "ID\tRACK\tSTATE\tADMIN\tWEIGHT_TB\tADDR\tVERSION\tUP_SINCE")
	up := 0
	for _, n := range nodes {
		state, since := "DOWN", "-"
		if n.Up {
			state, since = "up", n.UpSince.Local().Format("2006-01-02 15:04:05")
			up++
		}
		fmt.Fprintf(w, "%s\t%s\t%s\t%s\t%g\t%s\t%s\t%s\n", n.ID, n.Rack, state, n.Admin, n.WeightTB,
			dash(n.Addr), dash(n.Version), since)
	}
	w.Flush()
	fmt.Printf("\n%d nodes, %d up\n", len(nodes), up)
	return nil
}

func placementShow(ctx context.Context, c *cluster.Client, args []string) error {
	fs := flag.NewFlagSet("placement show", flag.ContinueOnError)
	size := fs.String("size", "", "volume size, e.g. 500GiB, 1TiB")
	replicas := fs.Int("replicas", 3, "copies per PG")
	vol := fs.String("volume", "00000000-0000-0000-0000-000000000001", "volume uuid")
	if err := fs.Parse(args); err != nil {
		return err
	}
	bytes, err := parseSize(*size)
	if err != nil {
		return err
	}
	nodes, err := c.ListNodes(ctx)
	if err != nil {
		return err
	}
	var cand []placement.Node
	for _, n := range nodes {
		if n.Up && n.Admin == schema.AdminIn { // eligibility rule: up and in
			cand = append(cand, placement.Node{ID: n.ID, Rack: n.Rack, Weight: n.WeightTB})
		}
	}
	m, err := placement.NewMap(cand)
	if err != nil {
		return err
	}
	pgs := placement.PGCount(bytes)
	fmt.Printf("volume %s, %s -> %d PG(s) of up to 64 GiB, %d replicas, %d eligible nodes\n\n",
		*vol, *size, pgs, *replicas, len(cand))
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "PG\tMEMBERS (first = preferred read)\tNOTE")
	perNode := map[string]int{}
	for pg := uint32(0); pg < pgs; pg++ {
		res, err := m.Place(placement.PGKey([]byte(*vol), pg), *replicas)
		if err != nil {
			return fmt.Errorf("pg %d: %w (need %d up+in nodes)", pg, err, *replicas)
		}
		note := ""
		if res.Degraded {
			note = "PLACEMENT_DEGRADED: fewer racks than replicas"
		}
		for _, id := range res.Members {
			perNode[id]++
		}
		fmt.Fprintf(w, "%d\t%s\t%s\n", pg, strings.Join(res.Members, ", "), note)
	}
	w.Flush()
	fmt.Println("\nreplicas per node:")
	for _, n := range cand {
		fmt.Printf("  %-12s %3d\n", n.ID, perNode[n.ID])
	}
	return nil
}

func parseSize(s string) (uint64, error) {
	units := []struct {
		suf string
		mul uint64
	}{{"TiB", 1 << 40}, {"GiB", 1 << 30}, {"MiB", 1 << 20}, {"TB", 1e12}, {"GB", 1e9}, {"T", 1 << 40}, {"G", 1 << 30}}
	for _, u := range units {
		if strings.HasSuffix(s, u.suf) {
			v, err := strconv.ParseFloat(strings.TrimSuffix(s, u.suf), 64)
			if err != nil || v <= 0 {
				break
			}
			return uint64(v * float64(u.mul)), nil
		}
	}
	return 0, fmt.Errorf("bad --size %q (examples: 500GiB, 1TiB)", s)
}

func dash(s string) string {
	if s == "" {
		return "-"
	}
	return s
}

func envOr(k, def string) string {
	if v := os.Getenv(k); v != "" {
		return v
	}
	return def
}

func fail(err error) {
	fmt.Fprintln(os.Stderr, "error:", err)
	os.Exit(1)
}
