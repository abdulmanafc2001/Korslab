// korsctl is the operator CLI.
//
//	korsctl node list
//	korsctl node drain|undrain|remove <id>
//	korsctl placement show --size 1TiB [--replicas 3] [--volume <uuid>]
//	korsctl disk list [--node NODE]
//	korsctl disk probe /dev/sdb
//	korsctl rvol create --name vol1 --size 100GiB [--replicas 3]
//	korsctl --rpc /path/sock volume create --name vol1 --size 100GiB
//	korsctl --rpc /path/sock volume list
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

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/keys"
	"korslab/controlplane/internal/placement"
	"korslab/controlplane/internal/schema"
)

const usage = `usage: korsctl [global flags] <command>

global flags:
  --etcd host:port,...   etcd endpoints for node/placement (default $NVX_ETCD or 127.0.0.1:2379)
  --rpc PATH             dataplane JSON-RPC Unix socket (default $NVX_RPC or /var/tmp/spdk.sock)
  --timeout DURATION     dataplane RPC timeout (default 1m)
  --kek-file PATH        KEK file for encryption/rewrap (default $KORSLAB_KEK_FILE)
  --old-kek-file PATH    old KEK file for key rewrap (records wrapped with it are re-wrapped)
  --tls-secret-file PATH cluster TLS secret, for tls host-key (default $KORSLAB_TLS_SECRET_FILE)
  --json                 print raw JSON for volume, pool and nexus commands

commands:
  node list                    show nodes, liveness and placement weight
  node drain <id>              stop placing new data on a node (admin out)
  node undrain <id>            allow placements again (admin in)
  node remove <id>             delete a stopped node's record
  node weight <id> <TB|reset>  override the node's placement weight (reset: the agent's)
  rebalance status             PG moves the rebalancer runs or waits for (node added, drained
    [--max-moving 0.05]        or reweighted), with the reason a waiting move cannot start;
                               --max-moving: the agents' --rebalance-max-moving
  placement show --size SIZE   show how a volume would be spread (dry run)
           [--replicas N] [--volume UUID]
  rebuild list                 every PG rebuild in the cluster: target node, progress, rate and
                               time left, then the total rate and the rebuilds per target node

  rvol create --name NAME --size SIZE [--replicas N] [--nexus NODE] [--pg-count N]
              [--encrypted] [--max-iops N] [--max-bw-mbps N] [--burst-iops N]
              [--snapshot SNAP] [--nfs [--fs ext4|xfs]]
                               create a replicated volume in etcd: each PG placed on its own
                               nodes with HRW (one per rack, striped over up to 16 nodes);
                               --snapshot restores a snapshot's layout and data. The agents
                               build shards and start the Nexus. --nfs: a shared (RWX)
                               volume served over NFSv4.1 by a gateway on its Nexus node
  nfs list                     shared volumes: gateway node, address, state; clients mount
                               <address>:/share (NFSv4.1, port from the address)
  rvol list                    replicated volumes: state, generation, nexus node, in sync
  rvol info NAME|UUID          members, shards and per-PG in-sync sets
  rvol qos NAME|UUID [--max-iops N] [--max-bw-mbps N] [--burst-iops N]
                               show or set per-volume IOPS/bandwidth limits (0 = unlimited)
  rvol lease NAME|UUID         show the active Nexus node's QoS rate lease
  rvol delete NAME|UUID        delete (the agents tear the volume down)
  rvol expand NAME|UUID SIZE   grow online (a striped volume keeps its PG count)
  rvol snapshot --volume NAME|UUID --name SNAP [--wait DURATION]
                               crash-consistent snapshot of every PG; waits until ready
  rvol snapshot-delete NAME|UUID
                               delete a snapshot (the agents remove it on every node)
  rvol attach NAME|UUID HOST [--nqn NQN]
                               let one host connect to the volume, and no other (the CSI driver
                               does this itself; needed without it when nodes serve over TLS)
  rvol detach NAME|UUID HOST   undo rvol attach
  rvol move NAME|UUID --to NODE
                               fail the Nexus over to NODE: new generation; the old Nexus is
                               fenced (etcd refuses its commits, the shards its I/O)

  tls host-key HOST | --nqn NQN
                               print a host's NVMe/TCP TLS key (needs --tls-secret-file); give
                               it to that host only, for korslab-csi --tls-key-file

  key rewrap                   re-wrap every key record under --kek-file; records wrapped
                               with --old-kek-file are unwrapped first (KEK rotation)

  disk list [--node NODE]      every node's disks as its agent found them (korslab-agent --disks):
                               eligible (empty), ineligible (with the reason) or member
  disk probe PATH              read-only check of one device or image on this machine
  disk add NODE DISK-ID [--wait 2m]
                               add an eligible disk to the node's pool while volumes run
                               (the agent needs --disk-claim manual or auto)
  disk remove NODE DISK-ID [--any-tier] [--wait 30m]
                               drain a disk of the node's pool (its data moves to the other
                               disks, same tier unless --any-tier) while volumes run, then
                               remove it from the pool and wipe its superblocks
  disk replace NODE FAILED-DISK-ID NEW-DISK-ID [--wait 2m]
                               replace a failed pool member with an empty disk in the same
                               slot (same tier, at least as large)

  pool open --path PATH [--data PATH ...] [--create] [--checkpoint-interval-ms N]
                               open (recover) the pool; --create initializes a formatted Tier 0
  pool add-disk --path PATH --tier nvme|ssd|hdd [--label LABEL] [--mirror]
                               format and add a data disk to the open pool; --mirror:
                               it also keeps a second copy of the journal and checkpoints
  pool info                    pool statistics and per-disk usage
  pool drain-disk ID [--any-tier] [--cancel] [--wait 30m]
                               move a member's data to the other disks (background); --cancel stops
  pool remove-disk ID [--no-wipe]
                               drop a drained member; wipes its superblocks unless --no-wipe
  pool mark-disk-failed ID     mark a member failed (no I/O until it is replaced)
  pool replace-disk ID --path PATH [--label LABEL]
                               replace a failed/missing member with an empty disk (same slot)

  volume create --name NAME --size SIZE [--tier nvme|ssd|hdd|any] [--thick]
                               create a thin (or --thick) volume (SIZE: 100GiB, 1TiB, ...)
  volume grow NAME SIZE        grow a volume online to SIZE (shrink is not supported)
  volume list                  volumes with allocation, sharing and PG count
  volume info NAME             volume details plus Nexus UUID and targets
  volume snapshot VOLUME NAME  create a read-only point-in-time copy
  volume clone SNAPSHOT NAME   create a writable copy of a snapshot
  volume restore VOLUME SNAPSHOT
                               roll a volume back to a snapshot of the same size
  volume delete NAME           delete a volume, snapshot or clone

  nexus list                   routing of every volume
  nexus info NAME              UUID, 256 MiB segments, PG count and targets
`

func main() {
	endpoints := flag.String("etcd", envOr("NVX_ETCD", "127.0.0.1:2379"), "comma-separated etcd endpoints")
	rpcSock := flag.String("rpc", envOr("NVX_RPC", "/var/tmp/spdk.sock"), "dataplane JSON-RPC Unix socket")
	rpcTimeout := flag.Duration("timeout", time.Minute, "dataplane RPC timeout")
	kekFile := flag.String("kek-file", envOr(keys.EnvFile, ""), "KEK file for encrypted volume keys and rewrap")
	oldKek := flag.String("old-kek-file", "", "old KEK file for key rewrap")
	tlsFile := flag.String("tls-secret-file", envOr(keys.EnvTLSFile, ""), "cluster TLS secret, for tls host-key")
	jsonOut := flag.Bool("json", false, "print raw JSON for volume, pool and nexus commands")
	flag.Usage = func() { fmt.Fprint(os.Stderr, usage) }
	flag.Parse()
	args := flag.Args()
	if len(args) < 1 {
		flag.Usage()
		os.Exit(2)
	}
	switch args[0] {
	case "disk":
		if len(args) >= 2 && args[1] == "probe" {
			if err := diskProbe(args[2:]); err != nil {
				fail(err)
			}
			return
		}
	case "tls":
		if len(args) < 2 || args[1] != "host-key" {
			flag.Usage()
			os.Exit(2)
		}
		if err := tlsHostKey(*tlsFile, args[2:]); err != nil {
			fail(err)
		}
		return
	case "volume", "pool", "nexus":
		if err := dataplaneCommand(*rpcSock, *rpcTimeout, *jsonOut, args); err != nil {
			fail(err)
		}
		return
	}
	if len(args) < 2 {
		flag.Usage()
		os.Exit(2)
	}
	c, err := cluster.Dial(strings.Split(*endpoints, ","), 5*time.Second)
	if err != nil {
		fail(err)
	}
	defer c.Close()
	if *kekFile != "" && !(args[0] == "key" && args[1] == "rewrap") {
		kp, err := keys.NewFileProvider(*kekFile)
		if err != nil {
			fail(fmt.Errorf("KEK: %w", err))
		}
		defer kp.Close()
		c.SetKeyProvider(kp)
	}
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
	case "node weight":
		err = nodeWeight(ctx, c, args[2:])
	case "rebalance status":
		err = rebalanceStatus(ctx, c, *jsonOut, args[2:])
	case "placement show":
		err = placementShow(ctx, c, args[2:])
	case "nfs list":
		err = nfsList(ctx, c, *jsonOut)
	case "rebuild list":
		err = rebuildList(ctx, c, *jsonOut)
	case "rvol create":
		err = rvolCreate(ctx, c, *jsonOut, args[2:])
	case "rvol list":
		err = rvolList(ctx, c, *jsonOut)
	case "rvol info":
		err = rvolInfo(ctx, c, *jsonOut, args[2:])
	case "rvol qos":
		err = rvolQoS(ctx, c, *jsonOut, args[2:])
	case "rvol lease":
		err = rvolLease(ctx, c, *jsonOut, args[2:])
	case "rvol delete":
		err = rvolDelete(ctx, c, args[2:])
	case "rvol expand":
		err = rvolExpand(ctx, c, *jsonOut, args[2:])
	case "rvol snapshot":
		err = rvolSnapshot(ctx, c, *jsonOut, args[2:])
	case "rvol snapshot-delete":
		err = rvolSnapshotDelete(ctx, c, args[2:])
	case "rvol attach":
		err = rvolAttach(ctx, c, *jsonOut, args[2:])
	case "rvol detach":
		err = rvolDetach(ctx, c, args[2:])
	case "rvol move":
		err = rvolMove(ctx, c, args[2:])
	case "key rewrap":
		err = keyRewrap(ctx, c, *jsonOut, *kekFile, *oldKek, args[2:])
	case "disk list":
		err = diskList(ctx, c, *jsonOut, args[2:])
	case "disk add":
		cancel() // it waits for the agent on its own deadlines
		err = diskAdd(context.Background(), c, args[2:])
	case "disk remove":
		cancel()
		err = diskRemove(c, args[2:])
	case "disk replace":
		cancel()
		err = diskReplace(context.Background(), c, args[2:])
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
	fmt.Fprintln(w, "ID\tRACK\tSTATE\tADMIN\tWEIGHT_TB\tADDR\tTLS\tVERSION\tUP_SINCE")
	up := 0
	for _, n := range nodes {
		state, since := "DOWN", "-"
		if n.Up {
			state, since = "up", n.UpSince.Local().Format("2006-01-02 15:04:05")
			up++
		}
		weight := fmt.Sprintf("%g", n.WeightTB)
		if n.WeightOverrideTB != nil {
			weight += fmt.Sprintf(" (set; agent %g)", n.ConfiguredWeightTB)
		}
		tls := "no"
		if n.TLS {
			tls = "yes"
		}
		fmt.Fprintf(w, "%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n", n.ID, n.Rack, state, n.Admin, weight,
			dash(n.Addr), tls, dash(n.Version), since)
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
	pgCount := fs.Uint("pg-count", 0, "placement groups (default: 1 per 64 GiB)")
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
	if *pgCount != 0 {
		pgs = uint32(*pgCount)
	}
	layout, err := m.PlaceVolume([]byte(*vol), pgs, *replicas, cluster.MaxMembers)
	if err != nil {
		return fmt.Errorf("%w (need %d up+in nodes)", err, *replicas)
	}
	fmt.Printf("volume %s, %s -> %d PG(s), %d replicas, %d eligible nodes, striped over %d\n\n",
		*vol, *size, pgs, *replicas, len(cand), len(layout.Nodes))
	w := tabwriter.NewWriter(os.Stdout, 0, 4, 2, ' ', 0)
	fmt.Fprintln(w, "PG\tMEMBERS (first = preferred read)\tNOTE")
	perNode := map[string]int{}
	for pg, members := range layout.PGs {
		note := ""
		racks := map[string]bool{}
		for _, id := range members {
			perNode[id]++
			for _, n := range cand {
				if n.ID == id {
					if racks[n.Rack] {
						note = "PLACEMENT_DEGRADED: fewer racks than replicas"
					}
					racks[n.Rack] = true
				}
			}
		}
		fmt.Fprintf(w, "%d\t%s\t%s\n", pg, strings.Join(members, ", "), note)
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
