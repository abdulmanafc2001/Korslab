// Package schema defines the etcd key layout (spec Section 5.3) and stored records.
// All keys live under one prefix so the cluster can share an etcd with other users.
package schema

import (
	"fmt"
	"strings"
	"time"
)

// Prefix is the root of every key this system writes.
const Prefix = "/korslab/v1"

// Node admin states. "in" nodes receive new placements; "out" nodes are drained.
const (
	AdminIn  = "in"
	AdminOut = "out"
)

// Node is the persistent membership record: /korslab/v1/nodes/<id>.
// It survives restarts and crashes, so a dead node stays visible as "down".
type Node struct {
	ID         string    `json:"id"`
	Addr       string    `json:"addr"`      // data-plane NVMe-oF address host:port
	Rack       string    `json:"rack"`      // failure domain
	WeightTB   float64   `json:"weight_tb"` // placement weight (usable capacity)
	Admin      string    `json:"admin"`     // in | out
	Registered time.Time `json:"registered"`
	// DownSince is set when the node's liveness lease is first seen missing and
	// cleared when it is back. The rebuild grace period (down_out_interval) runs from it.
	DownSince time.Time `json:"down_since,omitempty"`
	// WeightOverrideTB (Phase 3.3, korsctl node weight) replaces the agent's configured
	// weight for placement until it is reset; the rebalancer then moves PGs to match.
	WeightOverrideTB *float64 `json:"weight_override_tb,omitempty"`
	// TLS (Phase 3.7): the node's NVMe/TCP address accepts only TLS connections.
	TLS bool `json:"tls,omitempty"`
}

// HostNQNPrefix is the stable prefix of an application host's NQN. The controller and the
// node plugin must agree on it, and the host's TLS key is derived from the whole NQN.
const HostNQNPrefix = "nqn.2026-12.io.korslab:host-"

// HostNQN is the deterministic host NQN of an application host.
func HostNQN(hostID string) string { return HostNQNPrefix + hostID }

// EffectiveWeight is the placement weight: the operator's override, else the agent's.
func (n Node) EffectiveWeight() float64 {
	if n.WeightOverrideTB != nil {
		return *n.WeightOverrideTB
	}
	return n.WeightTB
}

// Alive is the liveness record: /korslab/v1/alive/<id>, bound to an etcd lease (TTL).
// It disappears on its own when the agent stops renewing.
type Alive struct {
	ID      string    `json:"id"`
	Version string    `json:"version"`
	Since   time.Time `json:"since"`
}

func NodesPrefix() string       { return Prefix + "/nodes/" }
func AlivePrefix() string       { return Prefix + "/alive/" }
func NodeKey(id string) string  { return NodesPrefix() + id }
func AliveKey(id string) string { return AlivePrefix() + id }

// Volume states.
const (
	VolCreating = "creating" // records written; agents build shards, the Nexus is not up yet
	VolReady    = "ready"    // the Nexus started once and wrote fresh metadata (Initialized)
	VolDeleting = "deleting" // agents tear down; the last one removes the records
)

// Member is one copy of a volume: a data-plane member id (1..16, the id the Nexus
// uses on disk) and the node that holds the shard. Ids are never reused within a volume.
type Member struct {
	ID   uint32 `json:"id"`
	Node string `json:"node"`
}

// Volume is /korslab/v1/volumes/<uuid> (spec 5.3). Members lists every node that hosts
// at least one PG; each PG record has its own member and in-sync sets (Phase 3.1
// striping: PGs of one volume are placed on different nodes).
//
// Generation is the fencing token: a Nexus claims the volume by incrementing it, and
// every in-sync change it commits is conditioned on the value it claimed. A Nexus that
// was replaced (or froze and came back) holds an older value, its commit is refused and
// it fences itself (spec 5.5 step 4, 10.1).
type Volume struct {
	UUID        string    `json:"uuid"`
	Name        string    `json:"name"`
	SizeBytes   uint64    `json:"size_bytes"`
	Replicas    int       `json:"replicas"`
	PGCount     uint32    `json:"pg_count"`
	Members     []Member  `json:"members"`
	NexusNode   string    `json:"nexus_node"`
	Generation  uint64    `json:"generation"`
	State       string    `json:"state"`
	Initialized bool      `json:"initialized"` // fresh Nexus metadata written: restarts pass in_sync
	Degraded    bool      `json:"placement_degraded,omitempty"`
	Created     time.Time `json:"created"`

	// CSI attachment (Phase 2 M8): RWO volumes have at most one attached host. The
	// Nexus agent exports an attached volume only to this host NQN.
	AttachedNode    string `json:"attached_node,omitempty"`
	AttachedHostNQN string `json:"attached_host_nqn,omitempty"`
	// SourceSnapshot is set when this volume is restored from a snapshot; each member
	// clones its local shard snapshot instead of creating an empty shard.
	SourceSnapshot string `json:"source_snapshot,omitempty"`
	// LayoutUUID (Phase 3.1) keys the segment -> PG hash; empty means UUID. A restored
	// volume inherits its snapshot source's layout key: its per-PG member sets are the
	// source's, so each segment must map to the same PG to find its data.
	LayoutUUID string `json:"layout_uuid,omitempty"`
	// AppliedSizeBytes is the size the Nexus has actually grown to (online expansion).
	AppliedSizeBytes uint64 `json:"applied_size_bytes,omitempty"`

	// Per-volume QoS (Phase 2 M9): limits enforced by the active Nexus token buckets.
	// Zero means unlimited; BurstIOPS is the ops bucket depth (0 = one second of MaxIOPS).
	MaxIOPS        uint64 `json:"max_iops,omitempty"`
	MaxBytesPerSec uint64 `json:"max_bytes_per_sec,omitempty"`
	BurstIOPS      uint64 `json:"burst_iops,omitempty"`

	// Encryption at rest (Phase 2 M10). Encrypted volumes share a lineage DEK with
	// every snapshot taken from them and every volume restored from those snapshots.
	Encrypted bool   `json:"encrypted,omitempty"`
	LineageID string `json:"lineage_id,omitempty"`

	// NFS (Phase 3.5) makes this a shared (RWX) volume: the node running its Nexus also
	// runs its NFS gateway (a file system on the volume, exported by NFS-Ganesha).
	NFS *NFSShare `json:"nfs,omitempty"`
}

// NFS file systems a shared volume can be formatted with.
const (
	FSExt4 = "ext4"
	FSXFS  = "xfs"
)

// NFSShare is a shared volume's gateway configuration.
type NFSShare struct {
	FSType string `json:"fs_type"` // ext4 or xfs
	// Port is the gateway's NFS port, unique in the cluster (reserved by NFSPortKey), so
	// any node can serve any share without a clash.
	Port int `json:"port"`
	// Formatted is set once the file system exists (or the volume was restored from a
	// snapshot of a shared volume): a gateway never formats a volume marked formatted.
	Formatted bool `json:"formatted,omitempty"`
}

// NFS gateway states.
const (
	NFSStarting = "starting" // attaching, mounting, starting NFS-Ganesha
	NFSServing  = "serving"  // the export answers on Addr
	NFSFailed   = "failed"   // the last start failed; Error says why, the agent retries
)

// NFSGateway is /korslab/v1/nfs/<uuid>: where a shared volume is served now, written by
// the agent of its Nexus node. Clients (and the CSI controller's Service endpoints)
// follow Addr.
type NFSGateway struct {
	Node       string    `json:"node"`
	Addr       string    `json:"addr"` // host:port of the NFS server
	Generation uint64    `json:"generation"`
	State      string    `json:"state"`
	Error      string    `json:"error,omitempty"`
	Since      time.Time `json:"since"`
}

func NFSPrefix() string          { return Prefix + "/nfs/" }
func NFSKey(uuid string) string  { return NFSPrefix() + uuid }
func NFSPortsPrefix() string     { return Prefix + "/nfsports/" }
func NFSPortKey(port int) string { return fmt.Sprintf("%s%d", NFSPortsPrefix(), port) }

// NFSPseudoPath is the path clients mount from a gateway: <addr>:/share.
const NFSPseudoPath = "/share"

// NFS port range for gateways: a new share takes the first free port.
const (
	NFSPortMin = 20490
	NFSPortMax = 29999
)

// QoS is the rate-limit configuration of a volume.
type QoS struct {
	MaxIOPS        uint64 `json:"max_iops,omitempty"`
	MaxBytesPerSec uint64 `json:"max_bytes_per_sec,omitempty"`
	BurstIOPS      uint64 `json:"burst_iops,omitempty"`
}

// QoS returns the volume's rate-limit configuration.
func (v Volume) QoS() QoS {
	return QoS{MaxIOPS: v.MaxIOPS, MaxBytesPerSec: v.MaxBytesPerSec, BurstIOPS: v.BurstIOPS}
}

// SetQoS sets the volume's rate-limit configuration.
func (v *Volume) SetQoS(q QoS) {
	v.MaxIOPS, v.MaxBytesPerSec, v.BurstIOPS = q.MaxIOPS, q.MaxBytesPerSec, q.BurstIOPS
}

// Validate rejects inconsistent QoS settings.
func (q QoS) Validate() error {
	if q.BurstIOPS > 0 && q.MaxIOPS == 0 {
		return fmt.Errorf("burst_iops %d requires max_iops", q.BurstIOPS)
	}
	return nil
}

// SegmentLayout returns the key of the volume's segment -> PG hash.
func (v *Volume) SegmentLayout() string {
	if v.LayoutUUID != "" {
		return v.LayoutUUID
	}
	return v.UUID
}

// MemberID returns the member id of node, or 0 if the node is not a member.
func (v *Volume) MemberID(node string) uint32 {
	for _, m := range v.Members {
		if m.Node == node {
			return m.ID
		}
	}
	return 0
}

// MemberNode returns the node of member id, or "" if the volume has no such member.
func (v *Volume) MemberNode(id uint32) string {
	for _, m := range v.Members {
		if m.ID == id {
			return m.Node
		}
	}
	return ""
}

// PendingMember is a replacement member being rebuilt into one PG. Replaces is the
// failed member it takes over from; it is dropped when the replacement enters in_sync.
//
// Move (Phase 3.3) marks a rebalancer move: Replaces is a healthy, in-sync member whose
// node is no longer in the PG's HRW placement (node added, drained or reweighted), or 0
// when the PG only lacks a member. Replaces stays in the PG, and in sync, until the new
// member is in sync (make-before-break); a move is never cancelled because Replaces is up.
type PendingMember struct {
	ID       uint32 `json:"id"`
	Replaces uint32 `json:"replaces,omitempty"`
	Move     bool   `json:"move,omitempty"`
}

// PG is /korslab/v1/pgs/<uuid>/<n>: the committed in-sync set (member ids). Members of
// the PG that are not in it are out or rebuilding; their degraded bitmaps live on the
// in-sync replicas. Epoch counts commits.
//
// Members is the PG's assigned member set. Empty means every Volume.Members entry
// (volumes written before M6); new volumes always fill it so each PG can have its own
// HRW replacement set.
type PG struct {
	Members []uint32        `json:"members,omitempty"`
	InSync  []uint32        `json:"in_sync"`
	Pending []PendingMember `json:"pending,omitempty"`
	Epoch   uint64          `json:"epoch"`
}

// PGMembers returns the member ids assigned to PG p.
func (v *Volume) PGMembers(p *PG) []uint32 {
	if len(p.Members) != 0 {
		return p.Members
	}
	ids := make([]uint32, len(v.Members))
	for i, m := range v.Members {
		ids[i] = m.ID
	}
	return ids
}

// Shard is /korslab/v1/shards/<uuid>/<node>: a member's local shard, exported over
// NVMe/TCP. Written by that node's agent once the shard exists and is exported.
type Shard struct {
	Node  string `json:"node"`
	ID    uint32 `json:"id"`
	Trid  string `json:"trid"`
	Ready bool   `json:"ready"`
	// SizeBytes is the logical volume size the shard has been grown to (without the
	// Nexus metadata prefix). The Nexus grows only after every in-sync shard reaches it.
	SizeBytes uint64 `json:"size_bytes,omitempty"`
}

// Volume and PG keys (spec 5.3). PGs and shards have prefixes of their own (not
// /volumes/<uuid>/pgs/<n> as in the spec) so a volume listing reads volume records only.
func VolumesPrefix() string               { return Prefix + "/volumes/" }
func VolumeKey(uuid string) string        { return VolumesPrefix() + uuid }
func NameKey(name string) string          { return Prefix + "/names/" + name }
func PGsPrefix(uuid string) string        { return Prefix + "/pgs/" + uuid + "/" }
func PGKey(uuid string, pg uint32) string { return fmt.Sprintf("%s%d", PGsPrefix(uuid), pg) }
func ShardsPrefix(uuid string) string     { return Prefix + "/shards/" + uuid + "/" }
func ShardKey(uuid, node string) string   { return ShardsPrefix(uuid) + node }
func LeaseKey(uuid string) string         { return Prefix + "/leases/" + uuid }

// RebalanceTokenKey is rewritten by every rebalancer move: a move commits only if the
// token is unchanged since its agent counted the PGs moving, so agents racing on the
// cluster-wide limit cannot all start a move from the same count.
func RebalanceTokenKey() string { return Prefix + "/rebalance/token" }

// QoSLease is /korslab/v1/qosleases/<uuid>: the rate-limit lease held by the active
// Nexus node. It is bound to an etcd lease (LeaseID) so a dead node's record disappears
// after TTL expiry; Generation fences it to the volume generation that acquired it.
type QoSLease struct {
	VolumeUUID string `json:"volume_uuid"`
	Node       string `json:"node"`
	Generation uint64 `json:"generation"`
	QoS
	Epoch   uint64    `json:"epoch"`
	LeaseID int64     `json:"lease_id"`
	Granted time.Time `json:"granted"`
	Renewed time.Time `json:"renewed"`
	Expires time.Time `json:"expires"`
}

func QoSLeasesPrefix() string        { return Prefix + "/qosleases/" }
func QoSLeaseKey(uuid string) string { return QoSLeasesPrefix() + uuid }

// Rebuild is /korslab/v1/rebuilds/<volume uuid>/<pg>/<member>: progress of one PG
// member's rebuild (Phase 3.2), published by the Nexus node's agent under a short lease,
// so a dead Nexus leaves no stale record. Removed once the member is in sync.
type Rebuild struct {
	Volume       string    `json:"volume"`
	UUID         string    `json:"uuid"`
	PG           uint32    `json:"pg"`
	Member       uint32    `json:"member"`
	Node         string    `json:"node"` // the node being rebuilt onto
	NexusNode    string    `json:"nexus_node"`
	Running      bool      `json:"running"` // copying now (else queued behind the parallel limit)
	TotalBytes   uint64    `json:"total_bytes"`
	LeftBytes    uint64    `json:"left_bytes"`
	WrittenBytes uint64    `json:"written_bytes"`
	BytesPerSec  uint64    `json:"bytes_per_sec"`
	ElapsedMS    uint64    `json:"elapsed_ms"`
	Updated      time.Time `json:"updated"`
}

func RebuildsPrefix() string                  { return Prefix + "/rebuilds/" }
func VolumeRebuildsPrefix(uuid string) string { return RebuildsPrefix() + uuid + "/" }
func RebuildKey(uuid string, pg, member uint32) string {
	return fmt.Sprintf("%s%d/%d", VolumeRebuildsPrefix(uuid), pg, member)
}

// Snapshot states (Phase 2 M8). A snapshot record is per volume image, not per node:
// each member node keeps one local read-only shard snapshot named snap-<uuid>.
const (
	SnapshotCreating = "creating" // agents coordinate the barrier and local snapshots
	SnapshotReady    = "ready"    // every member holds its local shard snapshot
	SnapshotDeleting = "deleting" // agents delete local snapshots; the last removes the record
	SnapshotFailed   = "failed"   // creation failed; agents clean up local snapshots
)

// SnapshotPhaseFreezing is set for an application-consistent snapshot before the Nexus
// I/O barrier: the node plugin on HostNode freezes the mounted filesystem and reports
// the result in a SnapshotFreezeNode record.
const SnapshotPhaseFreezing = "freezing"

// SnapshotPhaseSnapshotting is set by the owning Nexus agent after the I/O barrier is
// active: member agents may now take their local shard snapshots.
const SnapshotPhaseSnapshotting = "snapshotting"

// Snapshot is /korslab/v1/snapshots/<uuid>. Members is the in-sync member layout at
// snapshot time; restoring clones the local snapshot on each of those nodes. From Phase
// 3.4 the owning Nexus agent replaces Members and PGInSync with the Nexus's own in-sync
// sets once its write barrier is active, so a membership change between the request and
// the barrier can never make a stale copy part of the image.
//
// PGInSync (Phase 3.1) is each PG's in-sync member ids at snapshot time: a member's
// shard snapshot is trusted only for the PGs it was in sync for. Empty (snapshots from
// before 3.1) means every member in every PG. PGCount is the source's PG count.
type Snapshot struct {
	UUID       string     `json:"uuid"`
	Name       string     `json:"name"`
	SourceUUID string     `json:"source_uuid"`
	SizeBytes  uint64     `json:"size_bytes"`
	Members    []Member   `json:"members"`
	PGCount    uint32     `json:"pg_count,omitempty"`
	PGInSync   [][]uint32 `json:"pg_in_sync,omitempty"`
	// LayoutUUID is the source's segment -> PG hash key (empty: SourceUUID).
	LayoutUUID string `json:"layout_uuid,omitempty"`
	// Replicas is the source's copy count (Phase 3.4): a restore keeps it even when the
	// snapshot holds fewer copies of some PG, and the rebalancer adds the missing ones.
	Replicas int `json:"replicas,omitempty"`
	// Degraded (Phase 3.4): some member's local snapshot failed, so some PG has fewer
	// copies in the snapshot than it had in sync at the barrier (at least one each).
	Degraded bool `json:"degraded,omitempty"`
	// Cleanup lists members that are not part of the snapshot image (their local
	// snapshot failed or came too late) but may hold a local snapshot volume: their
	// agents delete it, and the entry goes once every one of them reports Deleted.
	Cleanup    []Member  `json:"cleanup,omitempty"`
	OwnerNode  string    `json:"owner_node,omitempty"`
	Generation uint64    `json:"generation,omitempty"`
	Phase      string    `json:"phase,omitempty"`
	State      string    `json:"state"`
	Error      string    `json:"error,omitempty"`
	Created    time.Time `json:"created"`

	// ApplicationConsistent requests an fsfreeze hook before the Nexus write barrier.
	// HostNode is the CSI-attached node whose node plugin freezes the staging mount.
	ApplicationConsistent bool   `json:"application_consistent,omitempty"`
	HostNode              string `json:"host_node,omitempty"`

	// Encryption at rest (Phase 2 M10): copied from the source volume; a snapshot and
	// every volume restored from it share the source lineage's DEK.
	Encrypted bool   `json:"encrypted,omitempty"`
	LineageID string `json:"lineage_id,omitempty"`
}

// SnapshotNode is /korslab/v1/snapshotnodes/<uuid>/<node>: one member's result.
type SnapshotNode struct {
	Node    string `json:"node"`
	Done    bool   `json:"done,omitempty"`
	Error   string `json:"error,omitempty"`
	Deleted bool   `json:"deleted,omitempty"`
}

// SnapshotFreezeNode is /korslab/v1/snapshotfreezes/<uuid>/<node>: the CSI node plugin's
// fsfreeze hook result for an application-consistent snapshot.
type SnapshotFreezeNode struct {
	Node   string `json:"node"`
	Frozen bool   `json:"frozen,omitempty"`
	Error  string `json:"error,omitempty"`
}

func SnapshotsPrefix() string                  { return Prefix + "/snapshots/" }
func SnapshotKey(uuid string) string           { return SnapshotsPrefix() + uuid }
func SnapshotNameKey(name string) string       { return Prefix + "/snapshotnames/" + name }
func SnapshotNamePrefix() string               { return Prefix + "/snapshotnames/" }
func SnapshotNodesPrefix(uuid string) string   { return Prefix + "/snapshotnodes/" + uuid + "/" }
func SnapshotNodeKey(uuid, node string) string { return SnapshotNodesPrefix(uuid) + node }
func SnapshotFreezesPrefix(uuid string) string { return Prefix + "/snapshotfreezes/" + uuid + "/" }
func SnapshotFreezeKey(uuid, node string) string {
	return SnapshotFreezesPrefix(uuid) + node
}
func SnapshotVolumeName(uuid string) string { return "snap-" + uuid }

// KeyRecord is /korslab/v1/keys/<lineage_id>: the lineage DEK wrapped under a KEK.
// The plaintext DEK is never stored here or logged. KEKID identifies the KEK that can
// unwrap WrappedDEK (lineage ID is the GCM AAD).
type KeyRecord struct {
	LineageID  string    `json:"lineage_id"`
	KEKID      string    `json:"kek_id"`
	WrappedDEK []byte    `json:"wrapped_dek"`
	Created    time.Time `json:"created"`
}

func KeysPrefix() string                   { return Prefix + "/keys/" }
func KeyRecordKey(lineageID string) string { return KeysPrefix() + lineageID }

// IDFromKey returns the last path element of a key.
func IDFromKey(key string) string {
	return key[strings.LastIndexByte(key, '/')+1:]
}

// ValidID accepts ids usable as a single key path element.
func ValidID(id string) error {
	if id == "" || len(id) > 64 {
		return fmt.Errorf("id must be 1-64 characters")
	}
	for _, c := range id {
		if !(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '-' || c == '_' || c == '.') {
			return fmt.Errorf("id %q: only letters, digits, '-', '_' and '.' are allowed", id)
		}
	}
	return nil
}

// Disk states in a node's inventory (spec 3.2, 11; Phase 2 M4.5).
const (
	DiskEligible   = "eligible"   // matches the node's filter and is completely empty
	DiskIneligible = "ineligible" // in use, holds data, or fails the filter: never touched
	DiskMember     = "member"     // carries a Korslab superblock (this or another pool)
)

// Disk is /korslab/v1/disks/<node>/<id>: one block device of a node, as its agent last
// saw it. ID is stable across reboots (WWN, NVMe EUI or serial; the kernel name only
// when the device reports none).
type Disk struct {
	ID         string    `json:"id"`
	Node       string    `json:"node"`
	Name       string    `json:"name"` // kernel name: sdb, nvme1n1
	Path       string    `json:"path"`
	ByID       []string  `json:"by_id,omitempty"`
	Model      string    `json:"model,omitempty"`
	Serial     string    `json:"serial,omitempty"`
	SizeBytes  uint64    `json:"size_bytes"`
	Rotational bool      `json:"rotational"`
	Tier       string    `json:"tier"` // nvme | ssd | hdd
	State      string    `json:"state"`
	Reason     string    `json:"reason,omitempty"`
	PoolUUID   string    `json:"pool_uuid,omitempty"` // member: the pool in its superblock
	PoolDiskID uint16    `json:"pool_disk_id,omitempty"`
	Seen       time.Time `json:"seen"`
}

func DisksPrefix() string                { return Prefix + "/disks/" }
func NodeDisksPrefix(node string) string { return DisksPrefix() + node + "/" }
func DiskKey(node, id string) string     { return NodeDisksPrefix(node) + id }

// Disk claim modes of a node agent (--disk-claim).
const (
	ClaimOff    = "off"    // never add a disk (default)
	ClaimManual = "manual" // add the eligible disks an operator asked for (korsctl disk add)
	ClaimAuto   = "auto"   // add every eligible disk
)

// DiskClaim is /korslab/v1/diskclaims/<node>/<id>: an operator's request to add a disk to
// the node's pool (korsctl disk add), with Action "remove" to drain it and take it out
// (korsctl disk remove), or with Action "replace" to put this (empty) disk into a failed
// member's slot (korsctl disk replace). The agent deletes it when done, or writes Error
// when it cannot be done; while a removal drains, it keeps Progress current.
type DiskClaim struct {
	Requested     time.Time `json:"requested"`
	Action        string    `json:"action,omitempty"`          // "" (add), DiskRemove or DiskReplace
	AnyTier       bool      `json:"any_tier,omitempty"`        // remove: the data may move to another tier
	ReplaceDiskID uint16    `json:"replace_disk_id,omitempty"` // replace: the failed member's pool disk id
	Progress      string    `json:"progress,omitempty"`
	Error         string    `json:"error,omitempty"`
}

// DiskRemove is the DiskClaim action that drains a member disk and removes it.
const DiskRemove = "remove"

// DiskReplace is the DiskClaim action that replaces a failed/missing member with this disk.
const DiskReplace = "replace"

func DiskClaimsPrefix(node string) string { return Prefix + "/diskclaims/" + node + "/" }
func DiskClaimKey(node, id string) string { return DiskClaimsPrefix(node) + id }
