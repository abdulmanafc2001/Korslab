#!/usr/bin/env python3
"""Generate the v4.1 master specification PDF."""
import sys
from reportlab.lib.pagesizes import A4
from reportlab.lib import colors
from reportlab.lib.units import mm
from reportlab.lib.styles import ParagraphStyle
from reportlab.lib.enums import TA_LEFT
from reportlab.platypus import (BaseDocTemplate, PageTemplate, Frame, Paragraph, Spacer,
                                Table, TableStyle, Preformatted, KeepTogether, PageBreak)
from reportlab.pdfgen import canvas as rl_canvas

OUT = sys.argv[1]
VER = "v4.1 Master"

NAVY = colors.HexColor("#0f172a")
BLUE = colors.HexColor("#1d4ed8")
GREY = colors.HexColor("#475569")
RULE = colors.HexColor("#cbd5e1")
ROW = colors.HexColor("#f8fafc")
CODEBG = colors.HexColor("#f6f8fb")
NEW = colors.HexColor("#047857")
REV = colors.HexColor("#b45309")

base = dict(fontName="Helvetica", fontSize=9.6, leading=13.6, textColor=colors.HexColor("#111827"))
S = {
    "kicker": ParagraphStyle("k", fontName="Helvetica-Bold", fontSize=8.5, textColor=BLUE, leading=11, spaceAfter=4),
    "title": ParagraphStyle("t", fontName="Helvetica-Bold", fontSize=21, leading=25, textColor=NAVY, spaceAfter=4),
    "sub": ParagraphStyle("s", fontName="Helvetica", fontSize=11, leading=15, textColor=GREY, spaceAfter=8),
    "meta": ParagraphStyle("m", **{**base, "fontSize": 8.8, "leading": 13}),
    "h1": ParagraphStyle("h1", fontName="Helvetica-Bold", fontSize=14, leading=18, textColor=NAVY, spaceBefore=12, spaceAfter=2, keepWithNext=1),
    "h2": ParagraphStyle("h2", fontName="Helvetica-Bold", fontSize=11, leading=14, textColor=BLUE, spaceBefore=9, spaceAfter=3, keepWithNext=1),
    "body": ParagraphStyle("b", **base, spaceAfter=5),
    "bullet": ParagraphStyle("bl", **base, leftIndent=14, bulletIndent=4, spaceAfter=3),
    "num": ParagraphStyle("n", **base, leftIndent=18, bulletIndent=2, spaceAfter=2),
    "cell": ParagraphStyle("c", **{**base, "fontSize": 8.4, "leading": 11}),
    "cellh": ParagraphStyle("ch", **{**base, "fontName": "Helvetica-Bold", "fontSize": 8.4, "leading": 11, "textColor": colors.white}),
    "code": ParagraphStyle("code", fontName="Courier", fontSize=7.9, leading=10.2, textColor=colors.HexColor("#1f2937")),
    "tag": ParagraphStyle("tag", fontName="Helvetica-Bold", fontSize=7.5, leading=10, spaceAfter=2, keepWithNext=1),
}


def c(t):
    return f'<font face="Courier" size="8.4" backColor="#eef2f7">{t}</font>'


story = []
P = lambda t, st="body": story.append(Paragraph(t, S[st]))


def h1(t):
    story.append(Paragraph(t, S["h1"]))
    rule = Table([[""]], colWidths=["100%"], rowHeights=[6],
                 style=[("LINEABOVE", (0, 0), (-1, -1), 0.8, RULE)])
    rule.keepWithNext = True
    story.append(rule)


def h2(t):
    story.append(Paragraph(t, S["h2"]))


def tag(kind, note=""):
    col = NEW if kind == "NEW" else REV
    story.append(Paragraph(f'<font color="{col.hexval().replace("0x", "#")}">&#9632; {kind} IN v4.1</font>'
                           + (f' <font color="#475569" face="Helvetica">— {note}</font>' if note else ""), S["tag"]))


def bullets(items):
    for it in items:
        story.append(Paragraph(it, S["bullet"], bulletText="•"))
    story.append(Spacer(1, 2))


def steps(items):
    for i, it in enumerate(items, 1):
        story.append(Paragraph(it, S["num"], bulletText=f"{i}."))
    story.append(Spacer(1, 4))


def code(src):
    pre = Preformatted(src.strip("\n"), S["code"])
    t = Table([[pre]], colWidths=["100%"])
    t.setStyle(TableStyle([
        ("BACKGROUND", (0, 0), (-1, -1), CODEBG),
        ("LINEBEFORE", (0, 0), (0, -1), 3, BLUE),
        ("BOX", (0, 0), (-1, -1), 0.5, RULE),
        ("LEFTPADDING", (0, 0), (-1, -1), 9), ("RIGHTPADDING", (0, 0), (-1, -1), 6),
        ("TOPPADDING", (0, 0), (-1, -1), 6), ("BOTTOMPADDING", (0, 0), (-1, -1), 6),
    ]))
    story.append(KeepTogether([t]))
    story.append(Spacer(1, 6))


def table(rows, widths, bold_first_col=True):
    data = [[Paragraph(x, S["cellh"]) for x in rows[0]]]
    for r in rows[1:]:
        data.append([Paragraph(f"<b>{x}</b>" if (i == 0 and bold_first_col) else x, S["cell"])
                     for i, x in enumerate(r)])
    t = Table(data, colWidths=widths, repeatRows=1)
    st = [("BACKGROUND", (0, 0), (-1, 0), NAVY),
          ("GRID", (0, 0), (-1, -1), 0.5, RULE),
          ("VALIGN", (0, 0), (-1, -1), "TOP"),
          ("LEFTPADDING", (0, 0), (-1, -1), 5), ("RIGHTPADDING", (0, 0), (-1, -1), 5),
          ("TOPPADDING", (0, 0), (-1, -1), 4), ("BOTTOMPADDING", (0, 0), (-1, -1), 4)]
    for i in range(1, len(data)):
        if i % 2 == 0:
            st.append(("BACKGROUND", (0, i), (-1, i), ROW))
    t.setStyle(TableStyle(st))
    story.append(t)
    story.append(Spacer(1, 8))


W = A4[0] - 2 * 20 * mm

# ------------------------------------------------------------------ cover
P("LOW-LEVEL SYSTEM ARCHITECTURE &amp; DESIGN SPECIFICATION (MASTER)", "kicker")
P("Custom C / SPDK Distributed Storage Engine", "title")
P("Unified Block &amp; ReadWriteMany (RWX) Storage Platform for VMs and Kubernetes", "sub")
P("<b>Version:</b> 4.1 (Design-Review Revision of 4.0) &nbsp;&nbsp; <b>Data Plane:</b> C11/C17 + SPDK &nbsp;&nbsp; "
  "<b>Control Plane:</b> Go + etcd (Raft) + gRPC<br/>"
  "<b>Transports:</b> NVMe-oF (RDMA/TCP), iSCSI, Local Direct &nbsp;&nbsp; <b>Supersedes:</b> v4.0 Unified Master", "meta")
story.append(Spacer(1, 4))
story.append(Table([[""]], colWidths=["100%"], rowHeights=[3],
                   style=[("LINEABOVE", (0, 0), (-1, -1), 2, NAVY)]))

# ------------------------------------------------------------------ change log
h1("0. Revision Summary: What Changed from v4.0")
P("Version 4.0 was reviewed for implementation feasibility. The overall architecture was judged buildable; "
  "the review found four correctness/performance defects and eight specification gaps. Version 4.1 resolves all of "
  "them. Sections that changed carry a <font color='#b45309'><b>REVISED IN v4.1</b></font> or "
  "<font color='#047857'><b>NEW IN v4.1</b></font> marker.")
table([
    ["#", "v4.0 Issue", "v4.1 Resolution", "Section"],
    ["1", "ETT maps whole 4 MB extents to one contiguous location, yet the non-T10-PI write path and the HDD log "
          "relocate individual 4 KB blocks. The mapping cannot represent this.",
     "Two placement modes. <b>Home extents</b> (flash) are updated in place, relying on the drive's 4 KB atomic "
     "write plus a <b>dual-CRC intent journal</b>, so data is never written twice. <b>Log-backed extents</b> (HDD) "
     "get a per-block <b>Block Map (BMAP)</b>.", "3.3, 3.5, 10.2, 11.2"],
    ["2", "After a snapshot, a 4 KB overwrite copies the entire 4 MB extent (up to 1,024x write amplification).",
     "<b>Grain-level CoW</b> at 64 KB with a parent pointer and a 64-bit owned-grain bitmap per extent. "
     "Worst case is 16x, and 1x for grain-aligned writes. A background flattener bounds read chains.", "3.2, 4.2"],
    ["3", "AES-XTS tweak and key scope undefined. A physical-LBA tweak breaks tiering, replica repair and clones.",
     "Encryption moves to the <b>Nexus</b>. One DEK per <b>volume lineage</b> (volume + snapshots + clones). "
     "<b>Tweak = logical LBA</b>. Replicas store identical ciphertext and never hold keys.", "10.4"],
    ["4", "Writes acked on quorum, but reads round-robin across any replica, so stale reads are possible.",
     "Ack only after <b>every replica in the in-sync set</b> completes. A replica leaves the set only through an "
     "etcd compare-and-swap that commits <i>before</i> the ack. Reads only from in-sync replicas.", "5.1, 5.3"],
    ["5", "Dirty-region bitmap kept only in Nexus memory.",
     "Persistent <b>write-intent bitmap</b> and <b>degraded bitmap</b>, stored on the replicas.", "5.2"],
    ["6", "Tiering behaviour during concurrent writes undefined.",
     "Iterative-copy <b>migration protocol</b> with dirty-grain tracking and a short bounded freeze.", "11.1"],
    ["7", "Quota leases had no expiry.", "Leases carry a <b>TTL</b>, heartbeat renewal, and fail-closed behaviour.", "8.1"],
    ["8", "Per-tenant QoS scope (node vs. cluster) unclear.",
     "Cluster-wide limits distributed as demand-weighted <b>rate leases</b> per node.", "8.2"],
    ["9", "Network corruption between Nexus and replica not covered.",
     "NVMe/TCP <b>HDGST/DDGST</b> mandatory. Replicas verify the Nexus-computed CRC on arrival.", "6, 10.2"],
    ["10", "On-disk format, journal and crash recovery unspecified.",
     "<b>On-disk layout</b>, B+ tree node format and step-by-step recovery procedure added.", "3.4, 3.5"],
    ["11", "NFS gateway failover time undocumented.", "RTO budget and grace-period tuning specified.", "7"],
    ["12", "Control-plane language open (Go or Rust). Phase 1 estimate optimistic.",
     "<b>Go + etcd</b> selected. Phase 0 (test harness) added. Estimates revised.", "2, 12"],
], [8 * mm, 52 * mm, 88 * mm, W - 148 * mm], bold_first_col=False)

# ------------------------------------------------------------------ 1
h1("1. Executive Summary &amp; Design Goals")
P("This master specification defines a scale-out, software-defined storage platform for Virtual Machines and "
  "Kubernetes stateful workloads. Its latency and IOPS goal is parity with OpenEBS Mayastor while adding enterprise "
  "data services. Responsibilities are split cleanly. A <b>C11/C17 lockless SPDK Data Plane</b> handles all hot I/O. "
  "A <b>Go Control Plane</b> backed by etcd (Raft) handles cluster membership, placement, fencing generations, quota "
  "and QoS leases, and the Kubernetes CSI APIs.")
table([
    ["Subsystem", "Target Capability", "Primary Implementation"],
    ["Data Plane", "Sub-millisecond lockless block I/O", "C11/C17, SPDK thread-per-core reactors, hugepage DMA"],
    ["Control Plane", "Cluster state, placement, fencing, leases, CSI", "Go, dedicated 3/5-node etcd cluster, gRPC"],
    ["Node Storage Pools", "Multi-disk heterogeneous pools (NVMe/SSD/HDD)",
     "64 MB slabs, 4 MB extents, 64 KB grains, Extent Translation Table (ETT), BMAP for log-backed extents"],
    ["Data Services", "Thin/Thick, CoW, Snapshots, Clones, Resize",
     "B+ tree LBA map + ETT refcounts + grain-level CoW + dual-CRC intent journal"],
    ["Replication", "Synchronous (Phase 2), Asynchronous (Phase 3)",
     "Nexus fan-out to in-sync set; persistent write-intent bitmaps; WAL delta shipping"],
    ["RWX Filesystem", "Shared POSIX storage for K8s &amp; VMs",
     "Phase 3: HA NFS-Ganesha over block; Phase 4: native MDS/DLM"],
    ["Security &amp; Integrity", "Per-lineage crypto, end-to-end CRC, fencing",
     "Nexus-side AES-256-XTS (logical tweak), CRC32C/T10-PI, NVMe PR, TLS 1.3 PSK, IPsec"],
], [34 * mm, 58 * mm, W - 92 * mm])

# ------------------------------------------------------------------ 2
h1("2. System Topology &amp; Thread-per-Core Reactor Model")
P("Each storage node runs a single user-space SPDK daemon pinned to dedicated physical cores (" + c("isolcpus") +
  ", " + c("nohz_full") + "). No mutexes, blocking syscalls or " + c("malloc()") +
  " calls are permitted on the I/O hot path. Lock-free atomics on per-extent counters are permitted (Section 11.1).")
bullets([
    "<b>Shared-Nothing Reactors:</b> each pinned core runs an SPDK event loop polling its NVMe queue pairs, RDMA/TCP "
    "poll groups and local IPC rings. Cross-core messages use lockless " + c("spdk_ring") + " SPSC/MPSC rings.",
    "<b>Memory Management:</b> all I/O and metadata buffers are pre-allocated from 2 MB / 1 GB hugepages via SPDK "
    "mempools (" + c("spdk_dma_zmalloc") + ") for zero-copy DMA between drives and NICs.",
    "<b>Control Plane (Go):</b> <font color='#b45309'><b>[REVISED]</b></font> a Go management agent runs on "
    "unpinned housekeeping cores. It talks to a dedicated 3- or 5-node etcd cluster (no custom Raft implementation) "
    "and to the local SPDK daemon over a Unix domain socket using SPDK JSON-RPC. Go was chosen for its native "
    "Kubernetes, CSI and etcd client ecosystem.",
    "<b>Every volume has a Nexus:</b> <font color='#b45309'><b>[REVISED]</b></font> even unreplicated (single-replica) "
    "volumes are fronted by a Nexus, so encryption, CRC generation, QoS and fencing live in exactly one layer.",
])

# ------------------------------------------------------------------ 3
h1("3. Storage Pool &amp; On-Disk Metadata Architecture")
h2("3.1 Unit Hierarchy")
tag("REVISED", "adds the 64 KB grain")
table([
    ["Unit", "Fixed Size", "Scope &amp; Purpose"],
    ["Block", "4 KB", "Minimum atomic I/O, checksum and encryption data unit. Drives are formatted to 4 KB LBAs."],
    ["Grain", "64 KB (16 blocks)", "CoW copy unit, dirty/write-intent bitmap unit, migration re-copy unit."],
    ["Extent", "4 MB (64 grains)", "Logical sharing, refcount, tiering and TRIM-reclaim unit; one ETT entry."],
    ["Slab", "64 MB (16 extents)", "Physical allocation unit checked out locklessly by SPDK reactors."],
], [24 * mm, 32 * mm, W - 56 * mm])

h2("3.2 Pool-Level Extent Translation Table (ETT)")
tag("REVISED", "parent pointer + owned-grain bitmap for grain-level CoW")
P("Volume B+ trees never store physical addresses. They map " + c("(volume_id, logical_extent_idx)") +
  " to an immutable " + c("extent_id") + ". The pool ETT maps " + c("extent_id") +
  " to its physical placement. Tiering, HDD garbage collection and disk evacuation therefore update one ETT entry "
  "and never walk snapshot trees.")
code("""
typedef enum { TIER_NVME = 0, TIER_SSD = 1, TIER_HDD = 2 } media_tier_t;

enum ett_flags {
    ETT_VALID      = 1u << 0,
    ETT_MIGRATING  = 1u << 1,   /* tiering/evacuation in progress (Sec 11.1)        */
    ETT_PINNED     = 1u << 2,   /* tier pinned by workload profile                  */
    ETT_LOG_BACKED = 1u << 3,   /* phys_ref is a BMAP page id, not a home LBA        */
    ETT_FROZEN     = 1u << 4,   /* final migration pass: new I/O parked (bounded)   */
};

typedef struct __attribute__((packed)) {
    uint64_t extent_id;         /* Immutable pool-wide identifier                    */
    uint64_t parent_extent_id;  /* 0 = none; source of grains not yet owned          */
    uint64_t owned_grains;      /* bit i set => 64 KB grain i is physically present  */
    uint64_t zeroed_grains;     /* bit i set => grain i was deallocated: reads zero   */
    uint64_t phys_ref;          /* HOME: first 4 KB LBA on disk_id; LOG: BMAP page id */
    uint32_t refcount;          /* B+ tree leaves + child extents referencing this   */
    uint16_t disk_id;           /* Local pool drive index                            */
    uint8_t  media_tier;        /* media_tier_t                                      */
    uint8_t  flags;             /* enum ett_flags                                    */
} ett_entry_t;                  /* 48 bytes                                          */
""")
P("<b>Memory sizing:</b> 48 bytes per 4 MB extent is about <b>12 MB of RAM per TB</b> of pool capacity. "
  "A 100 TB node keeps its whole ETT resident (about 1.2 GB of hugepage memory). Larger nodes page cold ETT ranges "
  "from the Tier 0 metadata region through an LRU cache.")

h2("3.3 Extent Placement Modes")
tag("NEW", "resolves the block-vs-extent mapping contradiction")
table([
    ["Mode", "Used For", "Physical Layout", "Overwrite Behaviour"],
    ["HOME", "TIER_NVME, TIER_SSD (default)", "4 MB contiguous range at " + c("phys_ref") + " on " + c("disk_id"),
     "In place. The 4 KB block write is atomic on the drive; CRC consistency comes from the dual-CRC intent journal "
     "(3.5). Data is written exactly once."],
    ["LOG_BACKED", "TIER_HDD; optional for SSD write-heavy random workloads",
     "Blocks scattered across 1 MB append-only log segments; located via an 8 KB BMAP page per extent",
     "Out of place. Each write appends to the open segment and updates the BMAP slot; old copy becomes garbage (11.2)."],
], [27 * mm, 34 * mm, 48 * mm, W - 109 * mm])
code("""
typedef struct __attribute__((packed)) {   /* one per 4 KB block of a LOG_BACKED extent */
    uint32_t segment_id;                   /* 1 MB log segment on the extent's disk      */
    uint8_t  block_in_segment;             /* 0..255                                     */
    uint8_t  flags;                        /* PRESENT, ZERO                              */
    uint16_t reserved;
} bmap_slot_t;                             /* BMAP page = 1,024 slots = 8 KB (Tier 0)    */
""")

h2("3.4 On-Disk Layout")
tag("NEW")
table([
    ["Region", "Location", "Contents"],
    ["Pool Superblock", "LBA 0 and last 4 KB of every disk",
     "magic, format version, " + c("pool_uuid") + ", " + c("disk_id") + ", " + c("media_tier") +
     ", capacity, region offsets, generation, CRC32C. The higher valid generation wins on mount."],
    ["Block Integrity Records (BIR)", "Start of every disk (about 0.1% of capacity)",
     "CRC32C per 4 KB data block on that disk (4 bytes per block), packed in 4 KB pages. Not used on T10-PI drives."],
    ["Metadata Journal", "Tier 0 only: one 256 MB ring per reactor",
     "Intent records (CRC, ETT, B+ tree, allocator) with group commit. Each reactor owns its ring, so no locks."],
    ["ETT, BMAP, B+ tree nodes, slab bitmap", "Tier 0 metadata area (mirrored on 2 Tier 0 disks when available)",
     "Checkpointed CoW metadata pages. A node with no NVMe uses its fastest SSD as Tier 0."],
    ["Data Slabs", "Remaining capacity", "64 MB slabs containing HOME extents or 1 MB log segments."],
], [36 * mm, 42 * mm, W - 78 * mm])
code("""
typedef struct __attribute__((packed)) {   /* 4 KB B+ tree node (volume LBA map) */
    uint32_t magic;            /* 'BPTN'                                         */
    uint16_t level;            /* 0 = leaf                                       */
    uint16_t nkeys;
    uint64_t volume_id;
    uint64_t generation;       /* checkpoint generation that wrote this node     */
    uint32_t crc32c;           /* over the whole node with this field = 0        */
    uint32_t reserved;
    /* leaf:     { uint32_t logical_extent_idx; uint64_t extent_id; }  x 340       */
    /* internal: { uint32_t first_key;          uint64_t child_page; } x 340       */
} bptree_node_hdr_t;
""")

h2("3.5 Dual-CRC Intent Journal &amp; Crash Recovery")
tag("NEW", "atomic data/checksum consistency without writing data twice")
P("<b>Requirement:</b> every data drive is formatted with a 4 KB LBA and reports an atomic write unit "
  "(NVMe " + c("AWUPF") + ") of at least one 4 KB block. A single 4 KB block therefore lands entirely old or "
  "entirely new after power loss and is never torn inside itself.")
P("<b>Write protocol for a HOME block</b> (non-T10-PI drives):")
steps([
    "Reactor appends an intent record " + c("{seq, extent_id, block_idx, old_crc, new_crc}") +
    " to its journal ring. Records are group-committed (one 4 KB journal write carries up to 128 records).",
    "<b>In parallel</b>, the data block is written in place to the extent's HOME range.",
    "The client is acknowledged only when both the journal write and the data write complete. "
    "No extra serial latency is added.",
    "The BIR page is updated lazily at checkpoint (every 5 s or 64 MB of journal), after which the record is retired.",
])
P("<b>Recovery on mount:</b>")
steps([
    "Read both superblock copies; choose the highest valid generation.",
    "Load the last metadata checkpoint (ETT, B+ tree roots, slab bitmap, BMAP pages).",
    "Replay each reactor's journal in " + c("seq") + " order. For each CRC intent, read the block and compute its CRC: "
    "<b>= new_crc</b>, so apply new_crc to the BIR; <b>= old_crc</b>, so the write never landed (it was never acked), "
    "keep old_crc; <b>neither</b>, so the block is genuinely corrupt: mark it bad and heal from a peer replica "
    "(replicated) or return " + c("EIO") + " on read (single replica).",
    "Replay ETT, B+ tree and allocator records (idempotent redo), write a new checkpoint, then open for I/O.",
])
P("LOG_BACKED blocks need no dual-CRC: the CRC is stored in the segment summary written with the segment, "
  "and the BMAP slot only flips after both are durable.")

# ------------------------------------------------------------------ 4
h1("4. Volume Engine: Thin/Thick, CoW, Snapshots, Clones &amp; Resize")
h2("4.1 Provisioning")
bullets([
    "<b>Thin:</b> " + c("extent_id") + " entries are allocated lazily on first write. Reads of unmapped extents or "
    "grains return a shared zero-filled DMA buffer without touching disk.",
    "<b>Thick:</b> all extents and backing 64 MB slabs are reserved at creation and charged to the tenant quota lease.",
])
h2("4.2 Grain-Level Copy-on-Write")
tag("REVISED", "replaces whole-extent copy")
P("A snapshot freezes the volume's B+ tree root and increments " + c("refcount") +
  " on referenced extents (lazily, per leaf, on first CoW). When the active volume writes into an extent E whose "
  "refcount is greater than 1:")
steps([
    "Allocate a new extent E' with " + c("parent_extent_id = E") + ", " + c("owned_grains = 0") +
    ", refcount 1. The active leaf switches from E to E'. E's refcount is unchanged overall: it loses the active "
    "leaf reference and gains the child reference from E'.",
    "For each 64 KB grain touched by the write: if the write covers the whole grain, write the new data directly; "
    "otherwise read the grain from E, merge, and write the full grain to E'. Set the grain's bit in "
    + c("owned_grains") + ".",
    "Reads of E' serve zeroed grains as zeroes, owned grains from E', and all other grains from the parent chain.",
])
table([
    ["Write Pattern After Snapshot", "v4.0 Cost", "v4.1 Cost"],
    ["4 KB random write", "4 MB copy (1,024x)", "64 KB grain copy (16x), first touch only"],
    ["64 KB aligned write", "4 MB copy (64x)", "No copy (1x)"],
    ["Sequential 1 MB write", "4 MB copy (4x)", "No copy (1x)"],
], [60 * mm, 45 * mm, W - 105 * mm])
P("<b>Flattener:</b> a rate-limited background poller copies the remaining grains into E' and drops the parent "
  "reference when 75% of grains are owned, or whenever a parent chain would exceed depth 2. Reads therefore never "
  "follow more than 2 hops. HOME extents reserve the full 4 MB at allocation. Quota is charged per 4 MB extent "
  "(a simple, predictable rule).")
h2("4.3 Instant Clones")
P("A writable clone creates a new B+ tree root pointing at a snapshot's root (O(1), zero physical capacity). "
  "Clones inherit the parent's encryption lineage and DEK (Section 10.4).")
h2("4.4 Online Resize")
P("Expansion updates the logical size in etcd and the volume superblock. The Nexus then emits an NVMe Namespace "
  "Attribute Changed AEN (or iSCSI Capacity Data Changed unit attention). Shrink is not supported online.")
h2("4.5 TRIM / UNMAP at Grain Granularity")
P("Deallocate of a full 64 KB grain sets its bit in " + c("zeroed_grains") + " and clears its owned bit (or marks a "
  "BMAP slot ZERO). Using a separate zero mask matters: simply clearing the owned bit of an extent with a parent "
  "would make the snapshot's old data visible again. A later write to the grain clears the zero bit. When every "
  "grain of an extent is zeroed, its leaf entry is removed and " + c("refcount") + " is decremented. Zero-refcount extents "
  "return to the slab allocator, and fully empty 64 MB slabs return to the pool and tenant quota lease. Sub-grain "
  "deallocates are recorded as zero-fill only if the protocol requires deterministic zeroes (DLFEAT).")

# ------------------------------------------------------------------ 5
h1("5. Replication Architecture")
P("Each volume is exposed by a single active <b>Nexus</b> (an SPDK virtual bdev) that fans out I/O to 1, 2 or 3 "
  "<b>Replicas</b> in separate failure domains. Per-volume state lives in etcd:")
code("""
/volumes/<uuid>  ->  { nexus_node, generation, in_sync_set: [replica...],
                       lineage_id, size_bytes, tenant_id, profile_id }
""")
h2("5.1 Synchronous Writes &amp; the In-Sync Set")
tag("REVISED", "fixes stale reads under quorum ack")
steps([
    "The Nexus dispatches each write in parallel to <b>every replica in the in-sync set</b>.",
    "The client is acknowledged only after <b>all</b> in-sync replicas complete.",
    "If a replica fails or exceeds " + c("io_timeout") + " (default 5 s), the Nexus removes it with an etcd "
    "<b>compare-and-swap conditioned on its own generation</b>. Only after the CAS commits are pending writes "
    "acknowledged, and the replica's degraded bitmap starts (5.2).",
    "If the CAS fails because the generation changed, this Nexus has been replaced. It fails all outstanding I/O and "
    "shuts itself down (see fencing, 10.1).",
    "A rebuilt replica rejoins the in-sync set through another CAS once its degraded bitmap is empty.",
])
P("Every member of the in-sync set is therefore always identical for all acknowledged writes, and any member can "
  "safely become the source after failover.")
h2("5.2 Persistent Write-Intent &amp; Degraded Bitmaps")
tag("REVISED", "previously memory-only")
bullets([
    "<b>Write-intent bitmap</b> (64 KB grain resolution): kept in a hidden metadata range of each replica's "
    "namespace and written with ordinary NVMe writes. A bit is set synchronously only on the first write to a clean "
    "grain, and cleared lazily after 5 s idle. After a Nexus crash, the new Nexus re-syncs only grains whose "
    "intent bit is set, so writes that were in flight cannot leave replicas divergent.",
    "<b>Degraded bitmap:</b> when a replica leaves the in-sync set, the remaining replicas record every grain "
    "written after that point in their own persistent bitmap. Rebuild survives a Nexus restart and streams only "
    "those grains under the rebuild QoS cap.",
])
h2("5.3 Read Policy")
P("Reads are served <b>only from in-sync replicas</b>: the local replica if co-located, otherwise the in-sync "
  "replica with the lowest outstanding queue depth. Rebuilding replicas are never read. A CRC mismatch on read "
  "triggers a re-read from another in-sync replica and an in-place repair of the bad copy.")
h2("5.4 Asynchronous Replication (Phase 3)")
P("For cross-region disaster recovery, the Nexus appends committed writes (ciphertext) to a Tier 0 WAL ring. "
  "A background shipper streams compressed delta batches to the remote cluster and publishes RPO watermarks to the "
  "Control Plane.")

# ------------------------------------------------------------------ 6
h1("6. Client Connectivity &amp; Transport Layer")
bullets([
    "<b>Remote Block (NVMe-oF):</b> SPDK " + c("nvmf") + " target over RDMA (RoCEv2 / InfiniBand) and TCP. "
    "<font color='#b45309'><b>[REVISED]</b></font> NVMe/TCP header and data digests (" + c("HDGST") + "/" +
    c("DDGST") + ", CRC32C) are <b>mandatory</b> for Nexus-to-Replica connections and recommended for clients.",
    "<b>Legacy Block (iSCSI):</b> SPDK " + c("iscsi") + " target with header/data digests enabled.",
    "<b>Local Direct:</b> QEMU/KVM via " + c("vhost-user-blk") + ". Containers via SPDK " + c("ublk") +
    " (kernel 6.0+), or local loopback NVMe/TCP on older kernels.",
])

# ------------------------------------------------------------------ 7
h1("7. ReadWriteMany (RWX) Filesystem")
bullets([
    "<b>Stage 1 (Phase 3): HA NFS-Ganesha.</b> An active-passive NFSv4.1/4.2 gateway runs on a replicated block "
    "volume formatted with XFS. Failover uses a Kubernetes Lease plus an NVMe Persistent Reservation preempt. "
    "<font color='#b45309'><b>[REVISED]</b></font> Ganesha's client-recovery database is stored on the same "
    "replicated volume, so it moves with the gateway.",
    "<b>Stage 2 (Phase 4): native clustered POSIX.</b> MDS cluster plus DLM storing directory trees and inode "
    "extents in the SPDK pool, accessed through a standard kernel/FUSE client.",
])
P("<b>Failover RTO budget (Stage 1):</b>")
table([
    ["Step", "Typical Time"],
    ["Lease expiry / failure detection", "10-15 s"],
    ["Reservation preempt + volume attach on standby", "1-3 s"],
    ["XFS log replay + Ganesha start", "2-5 s"],
    ["NFSv4 grace period (tuned down from 90 s default)", "15-30 s"],
    ["<b>Total expected client pause</b>", "<b>about 30-55 s</b>; I/O resumes without errors"],
], [100 * mm, W - 100 * mm])

# ------------------------------------------------------------------ 8
h1("8. Multi-Tenancy, Quota Leases &amp; Per-Tenant QoS")
h2("8.1 Distributed Quota Leases")
tag("REVISED", "adds TTL and failure behaviour")
code("""
typedef struct {
    uint64_t tenant_id;
    uint64_t granted_bytes;     /* 1-4 GB typical, sized from recent allocation rate */
    uint64_t used_bytes;        /* per-reactor counters summed on renewal            */
    uint64_t expires_at_ms;     /* lease TTL, default 5 min                          */
    uint64_t lease_epoch;
} quota_lease_t;
""")
bullets([
    "Etcd holds the authoritative " + c("tenant_hard_limit_bytes") + ". Nodes renew leases every 30 s by "
    "heartbeat and request more at 80% use. Freed capacity above 2x the lease size returns to the Control Plane.",
    "<b>Control Plane unreachable:</b> the node keeps allocating only within the unexpired lease. After expiry, new "
    "allocations fail with " + c("ENOSPC") + " (fail closed). Writes to already-allocated extents continue normally.",
    "<b>Node dies:</b> the Control Plane reclaims the unused portion of its leases after TTL expiry.",
])
h2("8.2 Per-Tenant QoS Rate Leases")
tag("REVISED", "defines cluster-wide scope")
P("A tenant's " + c("max_iops") + " and " + c("max_bw") + " are <b>cluster-wide</b>. Every 1 s the Control Plane "
  "splits them across nodes in proportion to each node's demand over the last 10 s, with a minimum floor per active "
  "node. Each node splits its share across reactors as lockless core-local token buckets, rebalanced every 100 ms. "
  "Bucket depth provides " + c("burst_iops") + ". SPDK's built-in per-bdev QoS is not used, because it serializes "
  "I/O through one thread.")

# ------------------------------------------------------------------ 9
h1("9. Kubernetes CSI Integration")
P("The CSI driver is written in Go alongside the Control Plane and implements CSI v1.9+.")
bullets([
    "<b>Controller plugin:</b> " + c("CreateVolume") + ", " + c("DeleteVolume") + ", " + c("CreateSnapshot") + ", " +
    c("ControllerPublishVolume") + " (Host NQN allow-listing on the Nexus), " + c("ControllerExpandVolume") + ".",
    "<b>Node plugin (DaemonSet):</b> " + c("NodeStageVolume") + " (connect NVMe-oF/iSCSI or " + c("ublk") +
    ", format), " + c("NodePublishVolume") + " (bind mount), " + c("NodeExpandVolume") +
    " (invoked by kubelet on the node to grow XFS/ext4 online).",
    "<b>Snapshots:</b> crash-consistent by default (Nexus I/O barrier across all in-sync replicas). Application "
    "consistency is opt-in via " + c("fsfreeze") + " hooks.",
])

# ------------------------------------------------------------------ 10
h1("10. Production Hardening, Security &amp; Observability")
h2("10.1 Split-Brain Prevention via NVMe Persistent Reservations")
bullets([
    "When the Control Plane elects a new Nexus, it increments " + c("generation") + " in etcd. The new Nexus issues "
    + c("PR_PREEMPT") + " with a key derived from the new generation to every replica. Stale writes from a "
    "partitioned old Nexus fail with <i>Reservation Conflict</i>.",
    "<font color='#b45309'><b>[REVISED]</b></font> Replicas persist reservation state across restarts "
    "(Persist Through Power Loss, PTPL). The new Nexus completes write-intent resync (5.2) before serving client I/O.",
    "The same mechanism fences Kubernetes worker nodes and the NFS gateway (Section 7).",
])
h2("10.2 End-to-End Integrity")
tag("REVISED")
steps([
    "The Nexus encrypts, then computes CRC32C per 4 KB block over the <b>ciphertext</b>.",
    "Transport digests (HDGST/DDGST) protect every byte on the wire.",
    "The replica re-computes the CRC on arrival and rejects mismatches. The write is retried, then the replica is "
    "ejected.",
    "Storage: on T10-PI drives (4096+8 / 4096+64 formats) the guard tag is written with the sector in one DMA. "
    "On other drives the CRC goes to the BIR via the dual-CRC journal (3.5).",
    "On read, a CRC mismatch triggers self-healing from another in-sync replica (5.3). The background scrubber "
    "verifies cold extents under the background QoS budget.",
])
h2("10.3 Incremental Rebuild &amp; TRIM Reclamation")
P("Rebuild is driven by the persistent degraded bitmap at 64 KB grain resolution (5.2), rate-limited by the "
  "rebuild QoS cap. TRIM and UNMAP reclamation follows Section 4.5.")
h2("10.4 Encryption (At-Rest &amp; In-Transit)")
tag("REVISED", "moved to the Nexus; lineage keys; logical tweak")
table([
    ["Decision", "v4.1 Rule", "Why"],
    ["Where", "In the <b>Nexus</b>, before CRC and fan-out",
     "Replicas store identical ciphertext. Repair and rebuild copy raw blocks without keys. "
     "Data on the replica network is already encrypted."],
    ["Key scope", "One DEK per <b>volume lineage</b> (root volume + all its snapshots and clones), "
     "wrapped by KMS (Vault/KMIP)",
     "Clones read shared extents without re-encryption. A cross-tenant clone requires a full re-encrypting copy."],
    ["Tweak", "AES-256-XTS, 4 KB data unit, <b>tweak = logical block number</b> within the volume",
     "Independent of physical placement, so tiering, GC and evacuation never touch ciphertext. "
     "Clones share the LBA layout, so the tweak still matches."],
    ["Rotation", "KEK rotation = re-wrap DEKs (instant). DEK rotation = re-encrypting clone, then switch",
     "Avoids per-block key versioning on the hot path."],
], [22 * mm, 62 * mm, W - 84 * mm])
bullets([
    "<b>NVMe/TCP:</b> TLS 1.3 with Pre-Shared Keys per the NVMe/TCP specification (not X.509 mTLS).",
    "<b>iSCSI:</b> IPsec ESP at the network layer (iSCSI has no native TLS standard).",
    "<b>RDMA (RoCEv2):</b> NIC-offloaded inline IPsec/PSP (for example, NVIDIA ConnectX-6 Dx or newer). "
    "Because the payload is already encrypted at the Nexus, this protects headers and metadata only, "
    "and is optional for trusted fabrics.",
])
h2("10.5 Lockless Observability &amp; Telemetry")
code("""
typedef struct __attribute__((aligned(64))) {
    uint64_t read_ops, write_ops, read_bytes, write_bytes;
    uint64_t crc_errors, pr_fence_rejects, rebuild_bytes_remaining;
    uint64_t cow_grain_copies, journal_bytes, migration_freeze_us_max;  /* v4.1 */
    uint64_t lat_hist_us[32];            /* 64-bit log2 microsecond buckets */
} core_metrics_t;
""")
P("A management core outside the reactor mask aggregates per-core metrics and serves Prometheus " + c("/metrics") +
  ", including per-tenant lease usage, in-sync set changes and rebuild progress.")

# ------------------------------------------------------------------ 11
h1("11. Multi-Disk Heterogeneous Pools, Tiering &amp; IOPS Workloads")
P("Each node aggregates NVMe (" + c("bdev_nvme") + "), SATA/SAS SSD (" + c("bdev_uring") + ") and HDD (" +
  c("bdev_uring") + " / " + c("bdev_aio") + ") into one pool. A disk failure degrades only the extents whose ETT "
  + c("disk_id") + " matches. Those are re-replicated from in-sync peers onto healthy local disks.")
h2("11.1 ETT-Backed Tiering &amp; Migration Protocol")
tag("REVISED", "defines behaviour under concurrent writes")
P("Each extent keeps an exponentially decaying IOPS heat counter. The rate-limited Tiering Poller selects "
  "candidates and moves each one as follows:")
steps([
    "Set " + c("ETT_MIGRATING") + " and allocate a destination. From now on, writers set the grain's bit in a "
    "per-migration 64-bit atomic <i>dirty mask</i> (lock-free " + c("atomic_fetch_or") + ").",
    "Copy pass: copy all owned grains to the destination, then atomically swap the dirty mask to 0 and re-copy "
    "only the grains that were dirtied. Repeat up to 3 passes, or until 4 or fewer grains are dirty.",
    "Final pass: set " + c("ETT_FROZEN") + ". New I/O to this extent is parked on the mover reactor's queue. Wait "
    "for the extent's in-flight counter to reach 0, copy the remaining dirty grains, verify CRCs, and publish the new "
    + c("disk_id") + "/" + c("phys_ref") + ".",
    "Clear the flags, resubmit parked I/O, and free the old location after an RCU-style grace period (all "
    "reactors have passed a quiescent point).",
])
P("Freeze time is bounded by at most 4 grain copies (under 1 ms to NVMe/SSD, a few ms to HDD) and is reported as "
  + c("migration_freeze_us_max") + ".")
h2("11.2 HDD Log-Structured Coalescing &amp; Garbage Collection")
P("Writes to LOG_BACKED extents are coalesced into sequential 1 MB segments. Each segment carries a summary "
  "(owner " + c("extent_id") + ", block index and CRC for each of its 256 blocks) and a 256-bit live-block bitmap. "
  "When a segment's live ratio falls below 40%, the GC poller appends the live blocks to a clean segment, updates "
  "their BMAP slots (Section 3.3), and frees the segment. GC shares the background QoS budget and yields whenever "
  "foreground HDD queue depth rises.")
h2("11.3 IOPS-Based Workload Profiles")
P("Profiles declare " + c("min_iops_guarantee") + " (admission control against each drive's rated IOPS budget), " +
  c("max_iops_limit") + ", " + c("burst_iops") + ", " + c("preferred_tier") + " and " + c("tiering_policy") +
  " (" + c("PINNED") + " / " + c("AUTO_TIER") + "). Each reactor enforces them with WDRR scheduling and the rate "
  "leases of Section 8.2. HDD-tier guarantees are capped at the drive's rated random IOPS (typically 150-250 per "
  "spindle).")

# ------------------------------------------------------------------ 12
h1("12. Phased Build Plan, Verification, Kernel &amp; Hardware Requirements")
tag("REVISED", "Phase 0 added; estimates updated")
table([
    ["Phase", "Deliverable Scope", "Est. Effort (3-5 Eng)"],
    ["Phase 0: Foundations", "Build system, SPDK pinning, CI, crash-consistency test harness (fault-injecting bdev "
     "that drops un-flushed writes at random points), fio benchmark suite.", "1-1.5 months"],
    ["Phase 1: Core Single-Node Block", "On-disk format (3.4), dual-CRC journal and recovery (3.5), multi-disk pool, "
     "ETT, B+ tree, grain-level CoW snapshots and clones, minimal single-replica Nexus, NVMe-oF/TCP, Go CLI.",
     "6-8 months"],
    ["Phase 2: Replicated Block &amp; CSI", "In-sync set replication, persistent bitmaps, PR fencing, rebuild, "
     "Go Control Plane on etcd, quota and QoS leases, CSI (RWO), Nexus-side AES-256-XTS.", "6-8 months"],
    ["Phase 3: RWX (NFS), RDMA &amp; Async", "HA NFS-Ganesha gateway, NVMe-oF/RDMA, TLS 1.3 PSK, iSCSI, async WAL "
     "replication, Prometheus telemetry.", "4-6 months"],
    ["Phase 4: Tiering, HDD GC &amp; Native RWX", "Migration protocol and tiering poller, LOG_BACKED extents and GC, "
     "WDRR profiles, optional native MDS/DLM.", "9-12+ months"],
], [40 * mm, W - 78 * mm, 38 * mm])
P("<b>Total:</b> about 26-35 months to the full feature set. A production-grade replicated block product "
  "(Phases 0-2) takes about 13-17 months.")
h2("12.1 Verification Strategy")
tag("NEW")
bullets([
    "<b>Crash consistency:</b> thousands of randomized power-cut runs per CI day against the fault-injecting bdev. "
    "Recovery must yield only acknowledged data, with zero false CRC errors.",
    "<b>Partition / fencing tests:</b> Jepsen-style network partitions between Nexus, replicas and etcd. Invariant: "
    "no acknowledged write is lost and no stale read is served.",
    "<b>Performance gates:</b> fio 4 KB random read/write QD1 latency and QD128 IOPS compared against a Mayastor "
    "baseline on identical hardware, checked every release.",
])
h2("12.2 Target Kernel &amp; Hardware Baseline")
bullets([
    "<b>Production:</b> bare-metal Linux, kernel 6.1+ LTS (6.0+ required for " + c("ublk") + "), hugepages ("
    + c("vm.nr_hugepages") + "), VFIO/IOMMU, CPUs with SSE4.2 / AES-NI / AVX2.",
    "<b>Drives:</b> <font color='#b45309'><b>[REVISED]</b></font> formatted to 4 KB LBA with an atomic write unit of at "
    "least 4 KB. Enterprise drives with power-loss protection (PLP) are strongly recommended for Tier 0 "
    "(journal and metadata). T10-PI-capable drives are preferred.",
    "<b>Memory:</b> hugepage budget is about 12 MB per TB for the ETT, plus I/O buffer pools (at least 4 GB per node).",
    "<b>Cluster:</b> at least 3 storage nodes plus a 3-node etcd cluster for Phase 2. RDMA inline encryption "
    "requires NVIDIA ConnectX-6 Dx or newer.",
    "<b>Development (for example WSL2):</b> compile, unit-test and run crash-consistency tests with SPDK "
    + c("bdev_malloc") + " / " + c("bdev_aio") + ". All latency, RDMA and hugepage benchmarking happens on "
    "bare-metal Linux.",
])


# ------------------------------------------------------------------ page decor
class NumberedCanvas(rl_canvas.Canvas):
    def __init__(self, *a, **k):
        super().__init__(*a, **k)
        self._saved = []

    def showPage(self):
        self._saved.append(dict(self.__dict__))
        self._startPage()

    def save(self):
        n = len(self._saved)
        for st in self._saved:
            self.__dict__.update(st)
            self.setStrokeColor(RULE)
            self.setLineWidth(0.6)
            self.line(20 * mm, 15 * mm, A4[0] - 20 * mm, 15 * mm)
            self.setFont("Helvetica", 7.8)
            self.setFillColor(GREY)
            self.drawString(20 * mm, 10.5 * mm, f"Custom C / SPDK Distributed Storage Architecture ({VER})")
            self.drawRightString(A4[0] - 20 * mm, 10.5 * mm, f"Page {self._pageNumber} of {n}")
            super().showPage()
        super().save()


doc = BaseDocTemplate(OUT, pagesize=A4, leftMargin=20 * mm, rightMargin=20 * mm, topMargin=18 * mm,
                      bottomMargin=22 * mm, title="Custom C / SPDK Distributed Storage Engine - v4.1 Master",
                      author="Architecture Team", subject="Low-level architecture & design specification")
frame = Frame(doc.leftMargin, doc.bottomMargin, doc.width, doc.height, id="f")
doc.addPageTemplates([PageTemplate(id="p", frames=[frame])])
doc.build(story, canvasmaker=NumberedCanvas)
print("written", OUT)
