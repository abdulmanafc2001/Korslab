package agent

import (
	"context"
	"log/slog"
	"testing"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/schema"
)

// Phase 3.2: the Nexus node's agent publishes one progress record per rebuilding PG
// member, throttled, and removes them as soon as the volume has no rebuild left.
func TestPublishRebuilds(t *testing.T) {
	c, err := cluster.Dial([]string{startAgentEtcd(t)}, 30*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	ctx := context.Background()
	a := &Agent{C: c, Node: schema.Node{ID: "node-a"}, Log: slog.Default()}
	v := schema.Volume{Name: "v1", UUID: "11111111-2222-4333-8444-555555555555",
		Members: []schema.Member{{ID: 1, Node: "node-a"}, {ID: 2, Node: "node-b"}, {ID: 3, Node: "node-c"}}}
	s := &cluster.VolumeState{Volume: v}
	ri := &rvolInfo{PGs: [][]rvolMemberInfo{
		{{ID: 1, State: "in_sync"}, {ID: 2, State: "rebuilding", Rebuild: &rvolRebuild{Running: true,
			TotalGrains: 100, LeftGrains: 40, WrittenBytes: 3 << 20, BytesPerSec: 1e6, ElapsedMS: 1500}}},
		{{ID: 1, State: "in_sync"}, {ID: 3, State: "rebuilding", Rebuild: &rvolRebuild{TotalGrains: 10, LeftGrains: 10}}},
		{{ID: 1, State: "in_sync"}, {ID: 2, State: "in_sync"}},
	}}
	if err := a.publishRebuilds(ctx, v, s, ri); err != nil {
		t.Fatal(err)
	}
	recs, err := c.ListRebuilds(ctx, v.UUID)
	if err != nil {
		t.Fatal(err)
	}
	if len(recs) != 2 {
		t.Fatalf("records %+v, want 2", recs)
	}
	r := recs[0]
	if r.PG != 0 || r.Member != 2 || r.Node != "node-b" || r.NexusNode != "node-a" || !r.Running ||
		r.TotalBytes != 100*grainBytes || r.LeftBytes != 40*grainBytes || r.WrittenBytes != 3<<20 ||
		r.BytesPerSec != 1e6 || r.Volume != "v1" {
		t.Fatalf("record %+v", r)
	}
	if recs[1].PG != 1 || recs[1].Node != "node-c" || recs[1].Running {
		t.Fatalf("second record %+v", recs[1])
	}
	// Within the throttle interval a change is not written yet.
	ri.PGs[0][1].Rebuild.LeftGrains = 20
	if err := a.publishRebuilds(ctx, v, s, ri); err != nil {
		t.Fatal(err)
	}
	if recs, _ = c.ListRebuilds(ctx, v.UUID); recs[0].LeftBytes != 40*grainBytes {
		t.Fatalf("throttled update written: %+v", recs[0])
	}
	// PG 1's rebuild finished and PG 0's is still going: after the interval, one record.
	ri.PGs[1][1] = rvolMemberInfo{ID: 3, State: "in_sync"}
	a.rbPublished[v.UUID] = rbPublish{at: time.Now().Add(-rebuildPublishEvery), count: 2}
	if err := a.publishRebuilds(ctx, v, s, ri); err != nil {
		t.Fatal(err)
	}
	if recs, _ = c.ListRebuilds(ctx, v.UUID); len(recs) != 1 || recs[0].LeftBytes != 20*grainBytes {
		t.Fatalf("after PG 1 finished: %+v", recs)
	}
	// The last rebuild finished: the record goes at once, throttle or not.
	ri.PGs[0][1] = rvolMemberInfo{ID: 2, State: "in_sync"}
	if err := a.publishRebuilds(ctx, v, s, ri); err != nil {
		t.Fatal(err)
	}
	if recs, _ = c.ListRebuilds(ctx, v.UUID); len(recs) != 0 {
		t.Fatalf("records left after every rebuild finished: %+v", recs)
	}
}
