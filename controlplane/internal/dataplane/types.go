package dataplane

// Volume is one entry from nvx_vol_list.
type Volume struct {
	Name        string `json:"name"`
	ID          uint64 `json:"id"`
	SizeMB      uint64 `json:"size_mb"`
	AllocatedMB uint64 `json:"allocated_mb"`
	Tier        string `json:"tier"`
	Snapshot    bool   `json:"snapshot"`
	Thick       bool   `json:"thick"`
	SharedMB    uint64 `json:"shared_mb"`
	PGCount     uint32 `json:"pg_count"`
	OriginID    uint64 `json:"origin_id,omitempty"`
	Origin      string `json:"origin,omitempty"`
}

// Nexus is the routing view of one volume from nvx_nexus_info / nvx_nexus_list.
type Nexus struct {
	Name      string   `json:"name"`
	UUID      string   `json:"uuid"`
	ID        uint64   `json:"id"`
	SizeMB    uint64   `json:"size_mb"`
	Snapshot  bool     `json:"snapshot"`
	ReadOnly  bool     `json:"read_only"`
	SegmentMB uint64   `json:"segment_mb"`
	PGCount   uint32   `json:"pg_count"`
	Targets   []string `json:"targets"`
}

// Pool is the nvx_pool_info result.
type Pool struct {
	UUID               string     `json:"uuid"`
	Path               string     `json:"path"`
	NDisks             uint32     `json:"ndisks"`
	Generation         uint64     `json:"generation"`
	Volumes            uint32     `json:"volumes"`
	SlabsTotal         uint32     `json:"slabs_total"`
	SlabsUsed          uint32     `json:"slabs_used"`
	ExtentsTotal       uint32     `json:"extents_total"`
	ExtentsUsed        uint32     `json:"extents_used"`
	Checkpoints        uint64     `json:"checkpoints"`
	JournalRecords     uint64     `json:"journal_records"`
	JournalBlockWrites uint64     `json:"journal_block_writes"`
	JournalUsedBlocks  uint64     `json:"journal_used_blocks"`
	JournalRingBlocks  uint64     `json:"journal_ring_blocks"`
	DirtyMarks         uint64     `json:"dirty_marks"`
	GrainFirstWrites   uint64     `json:"grain_first_writes"`
	Reads              uint64     `json:"reads"`
	Writes             uint64     `json:"writes"`
	Flushes            uint64     `json:"flushes"`
	CRCErrors          uint64     `json:"crc_errors"`
	TierFallbacks      uint64     `json:"tier_fallbacks"`
	ExtentsMoved       uint64     `json:"extents_moved"`
	DrainPending       uint32     `json:"drain_pending"`
	DrainError         string     `json:"drain_error,omitempty"`
	DisksMissing       uint32     `json:"disks_missing"`
	DisksFailed        uint32     `json:"disks_failed"`
	Unmaps             uint64     `json:"unmaps"`
	UnmapGrains        uint64     `json:"unmap_grains"`
	UnmapExtents       uint64     `json:"unmap_extents"`
	UnmapPartial       uint64     `json:"unmap_partial"`
	Flattens           uint64     `json:"flattens"`
	BgFlattens         uint64     `json:"bg_flattens"`
	FlattenPending     uint32     `json:"flatten_pending"`
	Disks              []PoolDisk `json:"disks"`
}

// PoolDisk is one member of a Pool.
type PoolDisk struct {
	DiskID       uint32 `json:"disk_id"`
	Path         string `json:"path"`
	Tier         string `json:"tier"`
	Tier0        bool   `json:"tier0"`
	MetaMirror   bool   `json:"metadata_mirror"`
	Label        string `json:"label"`
	ExtentsTotal uint32 `json:"extents_total"`
	ExtentsUsed  uint32 `json:"extents_used"`
	Failed       bool   `json:"failed"`
	State        string `json:"state"`        // active, draining, missing, failed or removed
	DataExtents  uint32 `json:"data_extents"` // extents whose data is on this disk
	ReadIOs      uint64 `json:"read_ios"`
	WriteIOs     uint64 `json:"write_ios"`
	Flushes      uint64 `json:"flushes"`
}

// OpenResult is the nvx_pool_open result.
type OpenResult struct {
	Generation   uint64 `json:"generation"`
	Disks        uint32 `json:"disks"`
	Volumes      uint32 `json:"volumes"`
	ExtentsTotal uint32 `json:"extents_total"`
	ExtentsUsed  uint32 `json:"extents_used"`
	DisksMissing uint32 `json:"disks_missing"`
	DisksFailed  uint32 `json:"disks_failed"`
	Recovery     struct {
		CheckpointGeneration uint64 `json:"checkpoint_generation"`
		JournalBlocks        uint64 `json:"journal_blocks"`
		JournalRecords       uint64 `json:"journal_records"`
		GrainsRescanned      uint64 `json:"grains_rescanned"`
		MS                   uint64 `json:"ms"`
		MetadataCopies       uint32 `json:"metadata_copies"`
		CheckpointDiskID     uint32 `json:"checkpoint_disk_id"`
		JournalDiskID        uint32 `json:"journal_disk_id"`
		MetadataFallbacks    uint32 `json:"metadata_fallbacks"`
		DisksMissing         uint32 `json:"disks_missing"`
		DisksFailed          uint32 `json:"disks_failed"`
		MissingDiskID        uint32 `json:"missing_disk_id"`
		GrainsStale          uint64 `json:"grains_stale"`
	} `json:"recovery"`
}

// DrainResult is the nvx_pool_drain_disk result.
type DrainResult struct {
	DiskID       uint32 `json:"disk_id"`
	Draining     bool   `json:"draining"`
	DrainPending uint32 `json:"drain_pending"`
}

// RemoveResult is the nvx_pool_remove_disk result.
type RemoveResult struct {
	DiskID uint32 `json:"disk_id"`
	Path   string `json:"path"`
	Wiped  bool   `json:"wiped"`
}

// AddDiskResult is the nvx_pool_add_disk result.
type AddDiskResult struct {
	DiskID     uint32 `json:"disk_id"`
	MetaMirror bool   `json:"metadata_mirror"`
}

// ReplaceResult is the nvx_pool_replace_disk result.
type ReplaceResult struct {
	DiskID   uint32 `json:"disk_id"`
	Path     string `json:"path"`
	Replaced bool   `json:"replaced"`
}

// MarkFailedResult is the nvx_pool_mark_disk_failed result.
type MarkFailedResult struct {
	DiskID uint32 `json:"disk_id"`
	Failed bool   `json:"failed"`
}
