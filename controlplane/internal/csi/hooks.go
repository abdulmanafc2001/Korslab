package csi

import (
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"time"

	"korslab/controlplane/internal/cluster"
	"korslab/controlplane/internal/schema"
)

type freezeMarker struct {
	SnapshotID  string `json:"snapshot_id"`
	VolumeID    string `json:"volume_id"`
	StagingPath string `json:"staging_path"`
}

func (n *Node) freezesDir() string { return filepath.Join(n.stateDir(), "freezes") }

func (n *Node) freezeMarkerPath(snapshotID string) string {
	return filepath.Join(n.freezesDir(), snapshotID+".json")
}

func (n *Node) readFreezeMarker(snapshotID string) (*freezeMarker, error) {
	b, err := os.ReadFile(n.freezeMarkerPath(snapshotID))
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var m freezeMarker
	if err := json.Unmarshal(b, &m); err != nil {
		return nil, fmt.Errorf("corrupt freeze marker: %w", err)
	}
	return &m, nil
}

func (n *Node) writeFreezeMarker(m freezeMarker) error {
	if err := os.MkdirAll(n.freezesDir(), 0o750); err != nil {
		return err
	}
	b, err := json.MarshalIndent(m, "", "  ")
	if err != nil {
		return err
	}
	tmp := n.freezeMarkerPath(m.SnapshotID) + ".tmp"
	if err := os.WriteFile(tmp, b, 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, n.freezeMarkerPath(m.SnapshotID))
}

func (n *Node) removeFreezeMarker(snapshotID string) error {
	err := os.Remove(n.freezeMarkerPath(snapshotID))
	if os.IsNotExist(err) {
		return nil
	}
	return err
}

func (n *Node) listFreezeMarkers() (map[string]freezeMarker, error) {
	out := map[string]freezeMarker{}
	ents, err := os.ReadDir(n.freezesDir())
	if err != nil {
		if os.IsNotExist(err) {
			return out, nil
		}
		return nil, err
	}
	for _, e := range ents {
		if e.IsDir() || !strings.HasSuffix(e.Name(), ".json") {
			continue
		}
		b, err := os.ReadFile(filepath.Join(n.freezesDir(), e.Name()))
		if err != nil {
			continue
		}
		var m freezeMarker
		if err := json.Unmarshal(b, &m); err != nil || m.SnapshotID == "" {
			continue
		}
		out[m.SnapshotID] = m
	}
	return out, nil
}

func (n *Node) listStates() ([]nodeState, error) {
	ents, err := os.ReadDir(n.stateDir())
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var out []nodeState
	for _, e := range ents {
		if e.IsDir() || !strings.HasSuffix(e.Name(), ".json") {
			continue
		}
		b, err := os.ReadFile(filepath.Join(n.stateDir(), e.Name()))
		if err != nil {
			continue
		}
		var st nodeState
		if err := json.Unmarshal(b, &st); err != nil || st.VolumeID == "" {
			continue
		}
		out = append(out, st)
	}
	return out, nil
}

func (n *Node) freezeMarkerForVolume(volumeID string) (string, bool) {
	markers, _ := n.listFreezeMarkers()
	for id, m := range markers {
		if m.VolumeID == volumeID {
			return id, true
		}
	}
	return "", false
}

func (n *Node) freezeForSnapshot(ctx context.Context, snapshotID, volumeID string) error {
	if m, err := n.readFreezeMarker(snapshotID); err != nil {
		return err
	} else if m != nil {
		return nil
	}
	st, err := n.readState(volumeID)
	if err != nil {
		return err
	}
	if st == nil {
		return fmt.Errorf("volume %s is not staged on node %s", volumeID, n.nodeID())
	}
	if st.Mode != "filesystem" {
		return fmt.Errorf("volume %s is raw block; fsfreeze requires a filesystem", volumeID)
	}
	if st.StagingPath == "" {
		return fmt.Errorf("volume %s has no staging path", volumeID)
	}
	mounted, err := n.mounter().IsMounted(ctx, st.StagingPath)
	if err != nil {
		return fmt.Errorf("check staging mount %s: %w", st.StagingPath, err)
	}
	if !mounted {
		return fmt.Errorf("staging path %s is not mounted", st.StagingPath)
	}
	m := freezeMarker{SnapshotID: snapshotID, VolumeID: volumeID, StagingPath: st.StagingPath}
	if err := n.writeFreezeMarker(m); err != nil {
		return err
	}
	if _, err := n.exec().Run(ctx, "fsfreeze", "-f", st.StagingPath); err != nil {
		_ = n.removeFreezeMarker(snapshotID)
		return fmt.Errorf("fsfreeze %s: %w", st.StagingPath, err)
	}
	n.log().Info("filesystem frozen for snapshot", "snapshot", snapshotID, "volume_id", volumeID, "staging", st.StagingPath)
	return nil
}

func (n *Node) thawForSnapshot(ctx context.Context, snapshotID string) error {
	m, err := n.readFreezeMarker(snapshotID)
	if err != nil {
		return err
	}
	if m == nil {
		return nil
	}
	if _, err := n.exec().Run(ctx, "fsfreeze", "-u", m.StagingPath); err != nil {
		s := strings.ToLower(err.Error())
		if !strings.Contains(s, "invalid argument") && !strings.Contains(s, "not frozen") {
			n.log().Warn("thaw filesystem", "snapshot", snapshotID, "staging", m.StagingPath, "err", err)
			return err
		}
	}
	if err := n.removeFreezeMarker(snapshotID); err != nil {
		return err
	}
	n.log().Info("filesystem thawed after snapshot", "snapshot", snapshotID, "volume_id", m.VolumeID, "staging", m.StagingPath)
	return nil
}

// SnapshotHooks reconciles application-consistent snapshots on one Kubernetes node.
// It watches etcd snapshots for volumes staged on this node, runs fsfreeze before the
// Nexus barrier and thaws after the snapshot leaves the creating state or disappears.
type SnapshotHooks struct {
	Node     *Node
	C        *cluster.Client
	Log      *slog.Logger
	Poll     time.Duration
	Timeout  time.Duration // per fsfreeze command (default 15 s)
	reported map[string]bool
}

func (h *SnapshotHooks) log() *slog.Logger {
	if h.Log != nil {
		return h.Log
	}
	return slog.Default()
}

func (h *SnapshotHooks) node() *Node {
	if h.Node == nil {
		h.Node = &Node{}
	}
	return h.Node
}

func (h *SnapshotHooks) timeout() time.Duration {
	if h.Timeout > 0 {
		return h.Timeout
	}
	return 15 * time.Second
}

func (h *SnapshotHooks) poll() time.Duration {
	if h.Poll > 0 {
		return h.Poll
	}
	return 500 * time.Millisecond
}

// Run reconciles until ctx ends. The etcd watch wakes it immediately; a periodic tick
// also recovers a missed event or a failed command.
func (h *SnapshotHooks) Run(ctx context.Context) error {
	if h.C == nil {
		return fmt.Errorf("snapshot hooks need an etcd client")
	}
	if h.reported == nil {
		h.reported = map[string]bool{}
	}
	kick := make(chan struct{}, 1)
	go func() {
		for ctx.Err() == nil {
			err := h.C.WatchVolumes(ctx, func() {
				select {
				case kick <- struct{}{}:
				default:
				}
			})
			if ctx.Err() != nil {
				return
			}
			h.log().Warn("snapshot hook watch failed", "err", err)
			select {
			case <-ctx.Done():
				return
			case <-time.After(time.Second):
			}
		}
	}()
	tick := time.NewTicker(h.poll())
	defer tick.Stop()
	if err := h.reconcileOnce(ctx); err != nil && ctx.Err() == nil {
		h.log().Warn("snapshot hook reconcile", "err", err)
	}
	for {
		select {
		case <-ctx.Done():
			return nil
		case <-kick:
		case <-tick.C:
		}
		if err := h.reconcileOnce(ctx); err != nil && ctx.Err() == nil {
			h.log().Warn("snapshot hook reconcile", "err", err)
		}
	}
}

func (h *SnapshotHooks) reconcileOnce(ctx context.Context) error {
	if h.reported == nil {
		h.reported = map[string]bool{}
	}
	n := h.node()
	nodeID := n.nodeID()
	snaps, err := h.C.ListSnapshots(ctx)
	if err != nil {
		return err
	}
	states, err := n.listStates()
	if err != nil {
		return err
	}
	byVolume := make(map[string]nodeState, len(states))
	for _, st := range states {
		byVolume[st.VolumeID] = st
	}
	markers, err := n.listFreezeMarkers()
	if err != nil {
		return err
	}
	seen := map[string]bool{}
	for _, s := range snaps {
		if !s.ApplicationConsistent {
			continue
		}
		seen[s.UUID] = true
		_, frozen := markers[s.UUID]
		switch s.State {
		case schema.SnapshotCreating:
			if s.HostNode != "" && s.HostNode != nodeID {
				continue
			}
			if frozen {
				if !h.reported[s.UUID] {
					if err := h.C.PutSnapshotFreeze(ctx, s.UUID, nodeID, schema.SnapshotFreezeNode{Frozen: true}); err != nil {
						return err
					}
					h.reported[s.UUID] = true
				}
				continue
			}
			if h.reported[s.UUID] {
				continue
			}
			if _, ok := byVolume[s.SourceUUID]; !ok {
				continue // volume not staged here (yet, or on another node)
			}
			cctx, cancel := context.WithTimeout(ctx, h.timeout())
			err := n.freezeForSnapshot(cctx, s.UUID, s.SourceUUID)
			cancel()
			if err != nil {
				h.log().Warn("fsfreeze hook failed", "snapshot", s.UUID, "volume", s.SourceUUID, "err", err)
				if perr := h.C.PutSnapshotFreeze(ctx, s.UUID, nodeID,
					schema.SnapshotFreezeNode{Error: err.Error()}); perr != nil {
					return perr
				}
				h.reported[s.UUID] = true
				continue
			}
			if err := h.C.PutSnapshotFreeze(ctx, s.UUID, nodeID, schema.SnapshotFreezeNode{Frozen: true}); err != nil {
				return err
			}
			h.reported[s.UUID] = true
		default:
			if frozen {
				cctx, cancel := context.WithTimeout(ctx, h.timeout())
				err := n.thawForSnapshot(cctx, s.UUID)
				cancel()
				if err != nil {
					h.log().Warn("fsfreeze thaw failed", "snapshot", s.UUID, "err", err)
					continue
				}
				_ = h.C.PutSnapshotFreeze(ctx, s.UUID, nodeID, schema.SnapshotFreezeNode{})
			}
			delete(h.reported, s.UUID)
		}
	}
	// A snapshot record disappeared or was deleted: thaw any marker left behind.
	for id := range markers {
		if seen[id] {
			continue
		}
		cctx, cancel := context.WithTimeout(ctx, h.timeout())
		err := n.thawForSnapshot(cctx, id)
		cancel()
		if err != nil {
			h.log().Warn("fsfreeze thaw failed for removed snapshot", "snapshot", id, "err", err)
		}
		delete(h.reported, id)
	}
	return nil
}
