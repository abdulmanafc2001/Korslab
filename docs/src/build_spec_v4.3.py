#!/usr/bin/env python3
"""Generate the v4.3 master specification PDF."""
import sys
from reportlab.lib.pagesizes import A4
from reportlab.lib import colors
from reportlab.lib.units import mm
from reportlab.lib.styles import ParagraphStyle
from reportlab.lib.enums import TA_LEFT
from reportlab.platypus import (BaseDocTemplate, PageTemplate, Frame, Paragraph, Spacer,
                                Table, TableStyle, Preformatted, KeepTogether, PageBreak)
from reportlab.pdfgen import canvas as rl_canvas
from reportlab.graphics.shapes import Drawing, Rect, String, Line

OUT = sys.argv[1]
VER = "v4.3 Master"

NAVY = colors.HexColor("#0f172a")
BLUE = colors.HexColor("#1d4ed8")
GREY = colors.HexColor("#475569")
RULE = colors.HexColor("#cbd5e1")
ROW = colors.HexColor("#f8fafc")
CODEBG = colors.HexColor("#f6f8fb")
NEW = colors.HexColor("#047857")
REV = colors.HexColor("#b45309")
V42 = colors.HexColor("#7c3aed")
V = "<font color='#7c3aed'><b>[v4.2]</b></font> "
V43C = colors.HexColor("#0e7490")
V3 = "<font color='#0e7490'><b>[v4.3]</b></font> "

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


def tag(kind, note="", ver="4.1"):
    col = V43C if ver == "4.3" else (V42 if ver == "4.2" else (NEW if kind == "NEW" else REV))
    story.append(Paragraph(f'<font color="{col.hexval().replace("0x", "#")}">&#9632; {kind} IN v{ver}</font>'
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


def diagram():
    dw, dh = W, 250
    d = Drawing(dw, dh)
    def box(x, y, w, h, t1, t2=None, fill="#eef2ff", stroke="#1d4ed8", fs=8.5):
        d.add(Rect(x, y, w, h, rx=4, ry=4, fillColor=colors.HexColor(fill), strokeColor=colors.HexColor(stroke),
                   strokeWidth=0.8))
        if t2:
            d.add(String(x + w / 2, y + h / 2 + 2, t1, fontName="Helvetica-Bold", fontSize=fs, textAnchor="middle"))
            d.add(String(x + w / 2, y + h / 2 - 9, t2, fontName="Courier", fontSize=7.2, textAnchor="middle",
                         fillColor=colors.HexColor("#334155")))
        else:
            d.add(String(x + w / 2, y + h / 2 - 3, t1, fontName="Helvetica-Bold", fontSize=fs, textAnchor="middle"))
    cx = dw / 2
    box(cx - 70, 222, 140, 22, "Client (VM / Pod)", fill="#f1f5f9", stroke="#475569")
    d.add(Line(cx, 222, cx, 204, strokeColor=colors.HexColor("#475569"), strokeWidth=1))
    box(cx - 150, 170, 300, 34, "Nexus: volume V (1 TB = 16 PGs, 4 shown)",
        "offset -> 256 MB segment -> jump_hash -> PG", fill="#e0e7ff")
    pg_x = [dw * f for f in (1 / 8, 3 / 8, 5 / 8, 7 / 8)]
    pg_col = ["#1d4ed8", "#047857", "#b45309", "#7c3aed"]
    for i, x in enumerate(pg_x):
        d.add(Line(cx, 170, x, 132, strokeColor=colors.HexColor("#94a3b8"), strokeWidth=0.8))
        box(x - 36, 110, 72, 22, f"PG {i}", fill="#ffffff", stroke=pg_col[i])
    rack_c = [dw * f for f in (1 / 6, 3 / 6, 5 / 6)]
    nodes = {}
    for r, rc in enumerate(rack_c):
        d.add(Rect(rc - 74, 2, 148, 50, rx=5, ry=5, fillColor=colors.HexColor("#f8fafc"),
                   strokeColor=colors.HexColor("#cbd5e1"), strokeWidth=0.6, strokeDashArray=[3, 2]))
        d.add(String(rc, 7, f"Rack {r + 1}", fontName="Helvetica", fontSize=7, textAnchor="middle",
                     fillColor=colors.HexColor("#64748b")))
        for j, off in enumerate((-36, 36)):
            name = "ABCDEF"[r * 2 + j]
            nodes[name] = rc + off
            box(rc + off - 30, 18, 60, 26, f"Node {name}", fill="#ffffff", stroke="#475569", fs=8)
    assign = {0: "ACE", 1: "BDF", 2: "ADF", 3: "BCE"}
    for i, ns in assign.items():
        for n in ns:
            d.add(Line(pg_x[i], 110, nodes[n], 44, strokeColor=colors.HexColor(pg_col[i]), strokeWidth=0.9))
    story.append(d)
    story.append(Paragraph("<i>Figure 1. One volume striped across six nodes. Each colour is one placement group "
                           "and its three replicas, placed one per rack by weighted HRW.</i>", S["cell"]))
    story.append(Spacer(1, 8))


def diagram2():
    dw, dh = W, 262
    d = Drawing(dw, dh)
    def box(x, y, w, h, t1, t2=None, fill="#eef2ff", stroke="#1d4ed8", fs=8.2):
        d.add(Rect(x, y, w, h, rx=4, ry=4, fillColor=colors.HexColor(fill), strokeColor=colors.HexColor(stroke),
                   strokeWidth=0.8))
        if t2:
            d.add(String(x + w / 2, y + h / 2 + 2, t1, fontName="Helvetica-Bold", fontSize=fs, textAnchor="middle"))
            d.add(String(x + w / 2, y + h / 2 - 9, t2, fontName="Helvetica", fontSize=7, textAnchor="middle",
                         fillColor=colors.HexColor("#334155")))
        else:
            d.add(String(x + w / 2, y + h / 2 - 3, t1, fontName="Helvetica-Bold", fontSize=fs, textAnchor="middle"))
    teal, grey, slate = "#0e7490", "#475569", "#94a3b8"
    lx, rx_ = dw * 0.27, dw * 0.75
    # path A
    d.add(String(lx, 250, "Path A: Direct (Linux / KVM hosts)", fontName="Helvetica-Bold", fontSize=8.5,
                 textAnchor="middle", fillColor=colors.HexColor(teal)))
    box(lx - 85, 212, 170, 28, "VM (unmodified guest)", "sees a normal virtio-blk disk", fill="#ecfeff", stroke=teal)
    d.add(Line(lx, 212, lx, 208, strokeColor=colors.HexColor(teal), strokeWidth=1))
    d.add(Rect(lx - 105, 150, 210, 58, rx=4, ry=4, fillColor=colors.HexColor("#f0fdfa"),
               strokeColor=colors.HexColor(teal), strokeWidth=0.8))
    d.add(String(lx, 194, "Hypervisor host", fontName="Helvetica-Bold", fontSize=8.2, textAnchor="middle"))
    d.add(String(lx, 181, "SPDK vhost-user-blk + libnexus", fontName="Helvetica", fontSize=7.4,
                 textAnchor="middle"))
    d.add(String(lx, 168, "(Embedded Nexus: encrypt, CRC, route, fan-out)", fontName="Helvetica", fontSize=7,
                 textAnchor="middle", fillColor=colors.HexColor("#334155")))
    d.add(String(lx, 156, "holds volume lease from etcd", fontName="Helvetica-Oblique", fontSize=7,
                 textAnchor="middle", fillColor=colors.HexColor("#334155")))
    # path B
    d.add(String(rx_, 250, "Path B: Standard (Windows, VMware, bare metal)", fontName="Helvetica-Bold",
                 fontSize=8.5, textAnchor="middle", fillColor=colors.HexColor(grey)))
    box(rx_ - 80, 212, 160, 28, "Host / VM", "NVMe-oF or iSCSI initiator", fill="#f1f5f9", stroke=grey)
    box(rx_ - 104, 150, 96, 34, "Nexus (active)", "ANA optimized", fill="#e0e7ff", stroke="#1d4ed8")
    box(rx_ + 8, 150, 96, 34, "Nexus (standby)", "ANA inaccessible", fill="#ffffff", stroke=slate)
    d.add(Line(rx_ - 20, 212, rx_ - 56, 184, strokeColor=colors.HexColor("#1d4ed8"), strokeWidth=1))
    d.add(Line(rx_ + 20, 212, rx_ + 56, 184, strokeColor=colors.HexColor(slate), strokeWidth=0.8,
               strokeDashArray=[3, 2]))
    # nodes
    xs = [dw * (i + 0.5) / 6 for i in range(6)]
    for i, x in enumerate(xs):
        box(x - 32, 30, 64, 28, f"Node {'ABCDEF'[i]}", "PG shards", fill="#ffffff", stroke=grey, fs=8)
    for x in xs:
        d.add(Line(lx, 150, x, 58, strokeColor=colors.HexColor(teal), strokeWidth=0.8))
        d.add(Line(rx_ - 56, 150, x, 58, strokeColor=colors.HexColor("#1d4ed8"), strokeWidth=0.5,
                   strokeDashArray=[2, 2]))
    d.add(String(dw / 2, 12, "Same storage nodes, same PG map, same on-disk format for both paths",
                 fontName="Helvetica-Oblique", fontSize=7.4, textAnchor="middle",
                 fillColor=colors.HexColor("#64748b")))
    story.append(d)
    story.append(Paragraph("<i>Figure 2. Two access paths. Path A runs the Nexus inside the hypervisor host, so the "
                           "VM's I/O goes straight to the storage nodes in one network hop. Path B keeps a remote Nexus "
                           "for clients that cannot run the library, with a standby Nexus taking over through ANA.</i>",
                           S["cell"]))
    story.append(Spacer(1, 8))

# ------------------------------------------------------------------ cover
P("LOW-LEVEL SYSTEM ARCHITECTURE &amp; DESIGN SPECIFICATION (MASTER)", "kicker")
P("Custom C / SPDK Distributed Storage Engine", "title")
P("Unified Block &amp; ReadWriteMany (RWX) Storage Platform for VMs and Kubernetes", "sub")
P("<b>Version:</b> 4.3 (Direct Client Access Revision) &nbsp;&nbsp; <b>Data Plane:</b> C11/C17 + SPDK &nbsp;&nbsp; "
  "<b>Control Plane:</b> Go + etcd (Raft) + gRPC<br/>"
  "<b>Transports:</b> NVMe-oF (RDMA/TCP), iSCSI, Local Direct &nbsp;&nbsp; <b>Supersedes:</b> v4.2", "meta")
story.append(Spacer(1, 4))
story.append(Table([[""]], colWidths=["100%"], rowHeights=[3],
                   style=[("LINEABOVE", (0, 0), (-1, -1), 2, NAVY)]))

# ------------------------------------------------------------------ change log
h1("0. Revision Summary")
h2("0.1 Changes in v4.3: Direct Client Access &amp; VM Integration")
P("v4.2 distributed each volume's data, but every I/O still passed through one remote Nexus: one extra network "
  "hop, and a per-volume ceiling set by that Nexus node's NIC and CPU. v4.3 adds a second access path in which the "
  "<b>Nexus runs inside the client host</b> as a library (the <i>Embedded Nexus</i>, " + c("libnexus") + "). It also "
  "corrects v4.2 Section 13, which suggested NVMe ANA multipath could route I/O per piece. ANA provides Nexus "
  "<i>failover</i> only, and is now specified as such. Changes carry a "
  "<font color='#0e7490'><b>NEW/REVISED IN v4.3</b></font> marker or a <font color='#0e7490'><b>[v4.3]</b></font> tag.")
table([
    ["#", "v4.3 Change", "Benefit", "Section"],
    ["1", "<b>Embedded Nexus</b> (" + c("libnexus") + "): the same C Nexus code built as a library and run on the "
          "client host", "One network hop instead of two; no shared remote front door; reuses the proven Nexus code",
     "13.1-13.3"],
    ["2", "<b>VM integration</b> through an SPDK vhost-user-blk process on KVM/QEMU hosts; Linux bare metal and "
          "containers through " + c("ublk"), "VMs use it with <b>no guest software</b>; live migration supported",
     "13.4, 13.5"],
    ["3", "<b>Volume lease</b> with fencing generation, enforced by storage nodes", "Exactly one writer per volume "
          "on either path; safe hand-off during live migration", "13.6"],
    ["4", "Encryption keys on hypervisor hosts under a host-trust policy", "Explicit trust boundary", "13.7"],
    ["5", "<b>ANA multipath</b> for the remote Nexus path: active + standby Nexus per volume",
     "Nexus node failure costs seconds of I/O pause instead of an outage", "13.8"],
    ["6", "Corrected future work (primary-copy offload, client-side EC)", "Accurate statement of what remains",
     "13.10"],
    ["7", "New Phase 5 and verification gates", "Effort made explicit", "12, 12.1, 13.9"],
], [8 * mm, 70 * mm, 66 * mm, W - 144 * mm], bold_first_col=False)
h2("0.2 Changes in v4.2: Distributed Volumes")
P("Version 4.2 makes the data layout fully distributed. In v4.1 each replica held a complete copy of a volume "
  "on one node, which capped volume size at one node's pool, made rebuilds slow (few sources and targets), and "
  "concentrated a busy volume's load on 3 nodes. v4.2 stripes every volume across the cluster while keeping the "
  "single-writer consistency model of v4.1. Sections changed in this revision carry a "
  "<font color='#7c3aed'><b>NEW/REVISED IN v4.2</b></font> marker or a <font color='#7c3aed'><b>[v4.2]</b></font> tag.")
table([
    ["#", "v4.2 Change", "Benefit", "Section"],
    ["1", "Volumes split into <b>256 MB segments</b> grouped into <b>per-volume placement groups (PGs)</b>",
     "Volume size no longer limited by one node; load spread over many nodes", "3.1, 5.1"],
    ["2", "Two-stage placement: <b>Jump Consistent Hash</b> (segment to PG) + <b>weighted Rendezvous/HRW</b> "
          "(PG to nodes, rack-aware); result stored in etcd",
     "Even balance, minimal data movement, mixed node sizes, any node removable, simpler than CRUSH", "5.2, 5.3"],
    ["3", "In-sync set, ack rule and bitmaps apply <b>per PG</b>; fencing covers every node of the volume",
     "v4.1 consistency guarantees kept unchanged", "5.5-5.7, 10.1"],
    ["4", "<b>Parallel rebuild</b> with down-out grace; <b>make-before-break</b> rebalancing",
     "20 TB node rebuilt in about 35 min instead of about 5.5 h; redundancy never drops below R", "5.8, 5.9"],
    ["5", "<b>Distributed snapshots</b> via Nexus I/O barrier", "Crash-consistent snapshots across all nodes", "5.10"],
    ["6", "Internal fabric: one NVMe-oF subsystem per node, one namespace per volume shard",
     "Connections scale with nodes, not volumes", "6"],
    ["7", "<b>Erasure coding</b> (4+2, 8+3) for capacity tiers", "67-73% usable capacity instead of 33%", "11.4"],
    ["8", "Optional <b>Copysets</b> placement constraint", "Lower data-loss probability under correlated failures",
     "5.2"],
    ["9", "Phase plan updated; future-work section added", "Honest effort estimates", "12, 13"],
], [8 * mm, 70 * mm, 66 * mm, W - 144 * mm], bold_first_col=False)
h2("0.3 Changes in v4.1 (Design Review of v4.0)")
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
     "etcd compare-and-swap that commits <i>before</i> the ack. Reads only from in-sync replicas.", "5.5, 5.7"],
    ["5", "Dirty-region bitmap kept only in Nexus memory.",
     "Persistent <b>write-intent bitmap</b> and <b>degraded bitmap</b>, stored on the replicas.", "5.6"],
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
    ["Distribution &amp; Placement", "Volumes striped across the cluster; parallel rebuild and rebalancing",
     "256 MB segments to per-volume PGs (Jump Hash) to nodes (weighted HRW, rack-aware); PG map in etcd"],
    ["Redundancy", "3-way replication (Phase 2); erasure coding 4+2 / 8+3 (Phase 4); async DR (Phase 3)",
     "Per-PG in-sync set and persistent bitmaps; bitmap-driven EC parity resync; WAL delta shipping"],
    ["Access Paths", "Direct path for KVM/Linux hosts; standard path for everyone else",
     "Embedded Nexus (libnexus) in SPDK vhost-user-blk / ublk; remote Nexus over NVMe-oF/iSCSI with ANA failover"],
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
    "<b>Distributed data, single front door:</b> " + V + "a volume's data is striped across many storage nodes "
    "(Section 5), but each volume still has exactly one active Nexus that orders and routes its I/O. Capacity, "
    "rebuild work and back-end load spread across the cluster while the simple single-writer consistency model "
    "of v4.1 is kept.",
    "<b>Where the Nexus runs:</b> " + V3 + "either on a storage node (remote Nexus, Path B) or inside the client host "
    "as " + c("libnexus") + " (Embedded Nexus, Path A, Section 13). It is the same code with the same rules; only "
    "its location differs. A volume has one active Nexus at a time, enforced by the volume lease (13.6).",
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
    ["Segment", "256 MB (64 extents)", "<font color='#7c3aed'><b>[v4.2]</b></font> Unit of distribution: a "
     "volume's address space is cut into segments, each mapped to one placement group."],
    ["Placement Group", "1 per 64 GB of volume (1-256 per volume)", "<font color='#7c3aed'><b>[v4.2]</b></font> "
     "Unit of placement, replica membership, rebuild and rebalancing."],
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
  "Clones inherit the parent's encryption lineage and DEK (Section 10.4). "
  "<font color='#7c3aed'><b>[v4.2]</b></font> CoW sharing is local to each node's pool, so a clone inherits its "
  "parent's PG placement (same segments, PGs and nodes). If the rebalancer later moves one of the clone's PGs, "
  "that PG is copied in full and stops sharing extents with the parent on the new node.")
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
h1("5. Distributed Data Layout, Placement &amp; Replication")
tag("REVISED", "section restructured for distributed volumes", ver="4.2")
P("Each volume is exposed by a single active <b>Nexus</b> (an SPDK virtual bdev). In v4.2 the Nexus no longer "
  "sends a volume's I/O to 2-3 whole-volume replicas. It routes each I/O to the <b>placement group</b> that owns "
  "that part of the volume, and every placement group has its own replicas spread across the cluster.")
h2("5.1 Segments &amp; Per-Volume Placement Groups")
tag("NEW", ver="4.2")
bullets([
    "A volume's address space is cut into <b>256 MB segments</b>.",
    "Each segment belongs to one of the volume's <b>placement groups (PGs)</b>: " +
    c("pg_count = clamp(ceil(size / 64 GB), 1, 256)") + ". A 64 GB volume has 1 PG, which behaves exactly like v4.1. "
    "A 1 TB volume has 16 PGs. Volumes of 16 TB or more have 256.",
    "Each PG is placed on <b>R nodes</b> (replication) or <b>k+m nodes</b> (erasure coding, 11.4) in distinct "
    "failure domains.",
    "<b>PGs are per volume and never shared between volumes.</b> Each PG therefore has exactly one writer (the "
    "volume's Nexus), so the v4.1 single-writer consistency rules apply unchanged, per PG. Ceph-style shared PGs "
    "would need cluster-wide map epochs and a primary per PG; that complexity is deliberately avoided.",
    "On each node, the PGs of one volume form a <b>volume shard</b>: a thin volume in the local pool that uses the "
    "same (sparse) LBA addresses as the full volume. The volume engine (Sections 3-4) and the encryption tweak "
    "(logical LBA, 10.4) are unchanged.",
])
diagram()
table([
    ["Property", "v4.1 (whole-volume replicas)", "v4.2 (distributed PGs)"],
    ["Maximum volume size", "One node's pool (for example 50 TB)", "Capacity of the whole tier in the cluster"],
    ["Rebuild after a 20 TB node fails", "About 5.5 h (few sources, 1 target, 1 GB/s)",
     "About 35 min (19 nodes in parallel, 500 MB/s each, throttled)"],
    ["Back-end load of one busy volume", "3 nodes", "Up to 3 x pg_count nodes"],
    ["Consistency model", "Single writer, in-sync set", "Identical, applied per PG"],
], [48 * mm, 58 * mm, W - 106 * mm])

h2("5.2 Placement Algorithm: Jump Hash + Weighted Rendezvous (HRW)")
tag("NEW", "chosen over CRUSH, consistent-hash rings and Maglev", ver="4.2")
table([
    ["Stage", "Algorithm", "Input to Output", "Why This Algorithm"],
    ["1. Segment to PG", "Jump Consistent Hash", c("hash64(volume_uuid, segment)") + ", " + c("pg_count") + " to " +
     c("pg_idx"),
     "No memory, near-perfect balance, very fast. When a volume grows and " + c("pg_count") + " increases, only "
     "about 1/n of segments move. Buckets are only ever added at the end, the one case Jump Hash supports."],
    ["2. PG to nodes", "Weighted Rendezvous (HRW) + failure-domain rule", c("(volume_uuid, pg_idx)") +
     ", eligible nodes to R nodes",
     "Weights handle mixed node sizes. Any node can be removed. Adding 1 node to n moves about 1/(n+1) of PGs. "
     "Rack awareness is a simple filter."],
    ["3. Persist", "etcd PG map", "Stage 2 result per PG",
     "Visible and overridable (pin, drain). Enables gradual make-before-break moves. No placement hashing on the "
     "I/O path."],
], [24 * mm, 32 * mm, 44 * mm, W - 100 * mm], bold_first_col=False)
code("""
/* Stage 1 (C, data plane): Lamping & Veach jump consistent hash */
static inline int32_t jump_hash(uint64_t key, int32_t num_buckets)
{
    int64_t b = -1, j = 0;
    while (j < num_buckets) {
        b   = j;
        key = key * 2862933555777941757ULL + 1;
        j   = (int64_t)((double)(b + 1) * ((double)(1LL << 31) / (double)((key >> 33) + 1)));
    }
    return (int32_t)b;
}
""")
code("""
// Stage 2 (Go, control plane): weighted rendezvous hashing with failure domains
func score(pg PGKey, n *Node) float64 {
    h := xxhash.Sum64(pg.Bytes(), n.ID[:])           // uniform 64-bit hash
    u := (float64(h>>11) + 0.5) / (1 << 53)          // uniform in (0,1)
    return -n.Weight / math.Log(u)                   // same maths as Ceph straw2
}

func place(pg PGKey, nodes []*Node, r int) ([]*Node, error) {
    cands := eligible(nodes, pg.Tier)                // UP, not draining, capacity & IOPS budget
    sort.Slice(cands, func(i, j int) bool { return score(pg, cands[i]) > score(pg, cands[j]) })
    out, used := []*Node{}, map[string]bool{}
    for _, n := range cands {                        // best node per failure domain
        if !used[n.Rack] { out = append(out, n); used[n.Rack] = true }
        if len(out) == r { return out, nil }
    }
    return fallbackDistinctHosts(pg, cands, r)       // < r racks: alert PLACEMENT_DEGRADED
}
""")
bullets([
    "<b>Eligible nodes:</b> state UP, not draining, has the PG's tier, at least 10% free capacity after placement, and "
    "enough unreserved IOPS for the PG's share of " + c("min_iops_guarantee") + ".",
    "<b>Weight</b> = usable tier capacity in TB x health factor (1.0 normally, 0.5 with SMART warnings, 0 when draining).",
    "<b>Never</b> place two members of one PG on the same host. With fewer racks than R, fall back to distinct hosts "
    "and raise a " + c("PLACEMENT_DEGRADED") + " alert.",
    "<b>Why not CRUSH:</b> CRUSH lets thousands of clients compute placement without a central map. Here every I/O "
    "goes through a Nexus that already caches the etcd map, so that benefit is unused while CRUSH's rule language "
    "and tuning complexity would remain.",
    "<b>Copysets (optional, Phase 4):</b> restrict PG member sets to a precomputed list of copysets (scatter width "
    "4-8). This lowers the chance that a simultaneous 3-node failure destroys any PG, in exchange for less rebuild "
    "parallelism. It is selectable per cluster.",
])

h2("5.3 Cluster Metadata in etcd")
tag("NEW", ver="4.2")
code("""
/nodes/<node_id>         -> { rack, zone, state: UP|DOWN|DRAINING,
                              tiers: { nvme: {cap, free, iops}, ssd: {...}, hdd: {...} } }
/volumes/<uuid>          -> { nexus_node, generation, lineage_id, size_bytes, tenant_id, profile_id,
                              segment_size: 256MiB, pg_count, redundancy: {replica: 3} | {ec: [4, 2]} }
/volumes/<uuid>/pgs/<n>  -> { members: [node...], in_sync: [node...], pending: [node...],
                              state: ACTIVE|DEGRADED|REBUILDING|MOVING, map_epoch }
""")
P("Sizing: 10,000 volumes x 8 PGs on average x about 250 bytes is about 20 MB, well within etcd's recommended "
  "limits. The volume " + c("generation") + " is still per volume, because each volume has one Nexus.")

h2("5.4 Nexus I/O Routing")
tag("NEW", ver="4.2")
code("""
segment = offset / SEG_SIZE;                                   /* 256 MB                        */
pg      = jump_hash(hash64(volume_uuid, segment), pg_count);    /* at most ~8 loop iterations    */
targets = pg_table[pg].in_sync;                                /* cached array, <= 256 entries */
""")
P("The PG table lives in hugepage memory and is refreshed by the Go agent (JSON-RPC) on etcd watch events. "
  "An I/O crossing a segment boundary is split into per-segment child I/Os.")

h2("5.5 Synchronous Writes &amp; the In-Sync Set (per PG)")
tag("REVISED", "fixes stale reads under quorum ack")
steps([
    "The Nexus dispatches each write in parallel to <b>every replica in the in-sync set of the target PG</b>.",
    "The client is acknowledged only after <b>all</b> in-sync replicas complete.",
    "If a replica fails or exceeds " + c("io_timeout") + " (default 5 s), the Nexus removes it with an etcd "
    "<b>compare-and-swap conditioned on its own generation</b>. Only after the CAS commits are pending writes "
    "acknowledged, and the replica's degraded bitmap starts (5.6).",
    "If the CAS fails because the generation changed, this Nexus has been replaced. It fails all outstanding I/O and "
    "shuts itself down (see fencing, 10.1).",
    "A rebuilt replica rejoins the in-sync set through another CAS once its degraded bitmap is empty.",
])
P("Every member of the in-sync set is therefore always identical for all acknowledged writes, and any member can "
  "safely become the source after failover.")
h2("5.6 Persistent Write-Intent &amp; Degraded Bitmaps (per PG)")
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
h2("5.7 Read Policy")
P("Reads are served <b>only from in-sync replicas</b>: the local replica if co-located, otherwise the in-sync "
  "replica with the lowest outstanding queue depth. Rebuilding replicas are never read. A CRC mismatch on read "
  "triggers a re-read from another in-sync replica and an in-place repair of the bad copy.")
h2("5.8 Failure Recovery &amp; Parallel Rebuild")
tag("NEW", ver="4.2")
steps([
    "Affected Nexuses eject the failed member from each PG's in-sync set (5.5). I/O continues on the remaining members.",
    "A node that misses heartbeats for 15 s is marked DOWN. During a grace period (" + c("down_out_interval") +
    ", default 10 min) nothing is moved. If the node returns (reboot, upgrade), each PG catches up incrementally "
    "from its degraded bitmap (5.6).",
    "After the grace period, the Control Plane recomputes HRW for every PG that contained the node, excluding it. "
    "Each PG's replacement is its next-highest-scoring node, so replacements spread across the whole cluster.",
    "Each new member joins as " + c("pending") + " and copies only the PG's allocated extents from an in-sync "
    "member. Per-node limits (default 4 inbound and 4 outbound PG rebuilds) and the rebuild QoS cap apply.",
    "After the copy and a catch-up pass (degraded bitmap since copy start), a CAS moves the member into " +
    c("in_sync") + ".",
])
P("<b>Example:</b> 20 nodes, a node holding 20 TB fails. Each of the 19 survivors rebuilds about 1.05 TB at a "
  "throttled 500 MB/s, which takes <b>about 35 minutes</b>. Whole-volume replicas (v4.1) needed about 5.5 hours.")

h2("5.9 Rebalancing on Node Add, Drain &amp; Remove")
tag("NEW", ver="4.2")
bullets([
    "<b>Add:</b> recompute HRW for the tier's PGs. About 1/(n+1) of PGs gain the new node.",
    "<b>Make-before-break:</b> the incoming node joins as " + c("pending") + ", rebuilds, enters " + c("in_sync") +
    ", and only then does the displaced member leave. Redundancy never drops below R.",
    "<b>Throttle:</b> at most 5% of PGs move cluster-wide at once (configurable), at background priority.",
    "<b>Drain:</b> mark the node DRAINING (weight 0); the same moves empty it; then it can be removed safely.",
    "<b>Capacity note:</b> a moved PG is copied in full, so CoW sharing between clones is not preserved on the new node.",
])

h2("5.10 Distributed Snapshots")
tag("NEW", ver="4.2")
steps([
    "The Nexus raises an I/O barrier: new writes are queued and in-flight writes to all PGs are drained.",
    "Every node hosting a shard of the volume takes an O(1) shard snapshot (Section 4.2), in parallel.",
    "The barrier lifts. The barrier typically lasts a few milliseconds.",
])
P("The result is crash-consistent across all PGs. If any shard snapshot fails, the others are deleted and the "
  "snapshot fails as a whole.")

h2("5.11 Asynchronous Replication (Phase 3)")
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
    "<b>Nexus-to-Node Fabric:</b> <font color='#7c3aed'><b>[v4.2]</b></font> each storage node exposes one internal "
    "NVMe-oF subsystem with one namespace per hosted <i>volume shard</i>. A Nexus node opens one controller "
    "connection per remote node per reactor and reaches every shard through it, so connection count grows with "
    "nodes, not with volumes.",
    "<b>Direct Client (Embedded Nexus):</b> " + V3 + "KVM/QEMU hosts run an SPDK vhost-user-blk process that links "
    + c("libnexus") + " and serves virtio-blk to guests. Linux hosts and Kubernetes nodes use a " + c("ublk") +
    " daemon linking the same library. Both connect to the storage nodes' internal fabric directly (Section 13).",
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
    "partitioned old Nexus fail with <i>Reservation Conflict</i>. <font color='#7c3aed'><b>[v4.2]</b></font> The new "
    "Nexus preempts the shard namespace on <b>every node hosting any PG</b> of the volume before serving I/O.",
    "<font color='#b45309'><b>[REVISED]</b></font> Replicas persist reservation state across restarts "
    "(Persist Through Power Loss, PTPL). The new Nexus completes write-intent resync (5.6) before serving client I/O.",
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
    "On read, a CRC mismatch triggers self-healing from another in-sync replica (5.7). The background scrubber "
    "verifies cold extents under the background QoS budget.",
])
h2("10.3 Incremental Rebuild &amp; TRIM Reclamation")
P("Rebuild is driven by the persistent degraded bitmap at 64 KB grain resolution (5.6), rate-limited by the "
  "rebuild QoS cap. Placement-driven parallel rebuild and rebalancing follow Sections 5.8-5.9. TRIM and UNMAP "
  "reclamation follows Section 4.5.")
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
h2("11.4 Erasure-Coded Volumes (Phase 4)")
tag("NEW", ver="4.2")
P("For capacity and archive tiers, a volume may use erasure-coded PGs instead of replicas.")
table([
    ["Scheme", "Usable Capacity", "Failures Tolerated", "Min. Failure Domains", "Best For"],
    ["3-way replica", "33%", "2", "3", "NVMe/SSD, latency-critical (databases, etcd)"],
    ["EC 4+2", "67%", "2", "6", "SSD/HDD capacity, warm data"],
    ["EC 8+3", "73%", "3", "11", "HDD archive in large clusters"],
], [28 * mm, 28 * mm, 30 * mm, 34 * mm, W - 120 * mm])
bullets([
    "<b>Layout:</b> each EC PG has k data members and m parity members on k+m distinct failure domains (chosen by "
    "HRW). Stripe unit = one 64 KB grain; a full stripe = k grains.",
    "<b>Encoding:</b> done at the Nexus after encryption and CRC, using ISA-L Reed-Solomon (AVX2).",
    "<b>Full-stripe writes</b> write all k+m chunks in parallel. <b>Partial-stripe writes</b> read the old data and "
    "parity, compute the parity delta, and write new data plus parity (read-modify-write, about 2x replica latency). "
    "EC is therefore not allowed for volumes pinned to TIER_NVME and is recommended for LOG_BACKED/HDD extents.",
    "<b>Write hole:</b> the write-intent bitmap (5.6) is set before every stripe update. After a Nexus crash, "
    "parity is recomputed from the data chunks for every marked stripe before I/O resumes.",
    "<b>Degraded reads and repair:</b> any k chunks reconstruct the stripe. A chunk with a CRC failure is "
    "reconstructed and rewritten. A rebuild reads k chunks per stripe, so EC rebuilds generate k times the read "
    "traffic of replica rebuilds and get a separate QoS budget.",
])

h1("12. Phased Build Plan, Verification, Kernel &amp; Hardware Requirements")
tag("REVISED", "Phase 0 added; estimates updated")
tag("REVISED", "distribution and EC work added to Phases 2-4", ver="4.2")
table([
    ["Phase", "Deliverable Scope", "Est. Effort (3-5 Eng)"],
    ["Phase 0: Foundations", "Build system, SPDK pinning, CI, crash-consistency test harness (fault-injecting bdev "
     "that drops un-flushed writes at random points), fio benchmark suite.", "1-1.5 months"],
    ["Phase 1: Core Single-Node Block", "On-disk format (3.4), dual-CRC journal and recovery (3.5), multi-disk pool, "
     "ETT, B+ tree, grain-level CoW snapshots and clones, minimal single-replica Nexus, NVMe-oF/TCP, Go CLI.",
     "6-8 months"],
    ["Phase 2: Replicated Block &amp; CSI", "In-sync set replication, persistent bitmaps, PR fencing, rebuild, "
     "Go Control Plane on etcd, quota and QoS leases, CSI (RWO), Nexus-side AES-256-XTS. <b>[v4.2]</b> PG-shaped "
     "data model and weighted-HRW placement from day one (pg_count fixed at 1).", "6-8 months"],
    ["Phase 3: Distribution, RWX (NFS), RDMA &amp; Async", "<b>[v4.2]</b> Striped volumes (multi-PG, Jump Hash), "
     "parallel rebuild, make-before-break rebalancer, distributed snapshots. HA NFS-Ganesha gateway, NVMe-oF/RDMA, "
     "TLS 1.3 PSK, iSCSI, async WAL replication, Prometheus telemetry.", "7-10 months"],
    ["Phase 4: Tiering, EC, HDD GC &amp; Native RWX", "Migration protocol and tiering poller, LOG_BACKED extents and "
     "GC, WDRR profiles. <b>[v4.2]</b> Erasure coding (4+2, 8+3), optional Copysets. Optional native MDS/DLM.",
     "13-18+ months"],
    ["Phase 5: Direct Client &amp; ANA", "<b>[v4.3]</b> libnexus build, vhost-user-blk and ublk front-ends, volume "
     "lease and generation fencing, live-migration hand-off, OpenStack/Proxmox/CSI integration, ANA standby Nexus. "
     "Can run in parallel with Phase 4 using a separate team.", "5-8 months"],
], [40 * mm, W - 78 * mm, 38 * mm])
P("<b>Total:</b> about 33-45 months to the full feature set if Phase 5 runs in parallel with Phase 4, or about "
  "38-53 months with one team in sequence. A production-grade replicated block product (Phases 0-2) still takes "
  "about 13-17 months: v4.2 adds only the PG-shaped data model to Phase 2, so striping later needs no format "
  "migration, and v4.3 adds nothing to Phases 0-3.")
h2("12.1 Verification Strategy")
tag("NEW")
bullets([
    "<b>Crash consistency:</b> thousands of randomized power-cut runs per CI day against the fault-injecting bdev. "
    "Recovery must yield only acknowledged data, with zero false CRC errors.",
    "<b>Partition / fencing tests:</b> Jepsen-style network partitions between Nexus, replicas and etcd. Invariant: "
    "no acknowledged write is lost and no stale read is served.",
    "<b>Performance gates:</b> fio 4 KB random read/write QD1 latency and QD128 IOPS compared against a Mayastor "
    "baseline on identical hardware, checked every release.",
    "<b>Placement simulation:</b> " + "<font color='#7c3aed'><b>[v4.2]</b></font> " + "a Go simulator replays node "
    "add, fail and drain on clusters of 3-500 nodes. Gates: per-node load within 5% of its weight share, data moved "
    "at most 1.2x the theoretical minimum, and no PG with two members in one failure domain.",
    "<b>Lease and migration tests:</b> " + V3 + "partition a hypervisor during writes, then start the volume on a "
    "second host. Gates: storage nodes reject every write carrying the old generation; zero lost acknowledged writes "
    "across 1,000 live migrations under fio load; ANA failover pause under 10 s.",
])
h2("12.2 Target Kernel &amp; Hardware Baseline")
bullets([
    "<b>Production:</b> bare-metal Linux, kernel 6.1+ LTS (6.0+ required for " + c("ublk") + "), hugepages ("
    + c("vm.nr_hugepages") + "), VFIO/IOMMU, CPUs with SSE4.2 / AES-NI / AVX2.",
    "<b>Drives:</b> <font color='#b45309'><b>[REVISED]</b></font> formatted to 4 KB LBA with an atomic write unit of at "
    "least 4 KB. Enterprise drives with power-loss protection (PLP) are strongly recommended for Tier 0 "
    "(journal and metadata). T10-PI-capable drives are preferred.",
    "<b>Memory:</b> hugepage budget is about 12 MB per TB for the ETT, plus I/O buffer pools (at least 4 GB per node).",
    "<b>Cluster:</b> at least 3 storage nodes plus a 3-node etcd cluster for Phase 2. EC 4+2 needs at least 6 "
    "failure domains; EC 8+3 needs 11. RDMA inline encryption "
    "requires NVIDIA ConnectX-6 Dx or newer.",
    "<b>Development (for example WSL2):</b> compile, unit-test and run crash-consistency tests with SPDK "
    + c("bdev_malloc") + " / " + c("bdev_aio") + ". All latency, RDMA and hugepage benchmarking happens on "
    "bare-metal Linux.",
])

h1("13. Direct Client Access: Embedded Nexus, VM Integration &amp; ANA")
tag("NEW", "replaces v4.2 Section 13 (Future Work)", ver="4.3")
P("In v4.2 a volume's data is spread over the cluster, but every I/O enters through one remote Nexus. That costs a "
  "second network hop (client to Nexus, then Nexus to storage nodes) and caps one volume at what one Nexus node's "
  "NIC can carry: about 12 GB/s reads, or about 4 GB/s writes with 3 replicas on 100 GbE. v4.3 lets a client host "
  "<b>run the Nexus itself</b>. DAOS (" + c("libdaos") + ") and Ceph (" + c("librbd") + ") use the same principle: "
  "the client knows the placement map and talks to storage nodes directly. Unlike DAOS, this system keeps a "
  "block-device interface, so VMs and applications need no changes.")

h2("13.1 Two Access Paths")
table([
    ["", "Path A: Direct (Embedded Nexus)", "Path B: Standard (Remote Nexus)"],
    ["Who uses it", "KVM/QEMU hypervisors (OpenStack, Proxmox, oVirt, plain libvirt), Linux bare metal, "
     "Kubernetes nodes", "VMware ESXi, Hyper-V/Windows, bare-metal hosts without the agent, any NVMe-oF or iSCSI "
     "initiator"],
    ["Network hops per I/O", "1 (host to storage nodes)", "2 (host to Nexus to storage nodes)"],
    ["Single-volume ceiling", "The client host's own NIC; no shared bottleneck", "The Nexus node's NIC and CPU"],
    ["Software on client", "Storage agent (vhost or ublk daemon + libnexus)", "None beyond the OS initiator"],
    ["High availability", "Volume restarts on another host by taking over the lease", "ANA standby Nexus (13.8)"],
    ["Consistency rules", "Identical: same Nexus code, same per-PG in-sync set and bitmaps",
     "Identical"],
], [30 * mm, (W - 30 * mm) / 2, (W - 30 * mm) / 2])
diagram2()

h2("13.2 Embedded Nexus Library (libnexus)")
P("The Nexus is already a C/SPDK component. v4.3 builds the same source as a static library, " + c("libnexus") +
  ", with an SPDK bdev interface on top. There is no second implementation of encryption, CRC, routing, "
  "replication, bitmaps or snapshot barriers, so both paths share one code base and one test suite.")
code("""/* libnexus public surface (simplified) */
int  nexus_open  (const char *vol_uuid, const nexus_opts_t *o, nexus_t **out); /* takes lease */
int  nexus_submit(nexus_t *n, nexus_io_t *io);           /* async, on caller's reactor */
int  nexus_flush (nexus_t *n, nexus_cb_t cb, void *arg);
int  nexus_freeze(nexus_t *n, nexus_cb_t cb, void *arg); /* I/O barrier: snapshot, migration */
void nexus_close (nexus_t *n);                           /* drains I/O, releases lease */""")
bullets([
    "<b>Placement:</b> the library watches " + c("/volumes/&lt;uuid&gt;/pgs/*") + " in etcd through the local agent "
    "and applies the same Jump Hash routing as Section 5.4. A storage node returns " + c("STALE_EPOCH") +
    " for an outdated " + c("map_epoch") + "; the library refetches the map and retries.",
    "<b>Resources:</b> 1-2 dedicated SPDK reactor cores and about 1 GB of hugepages per host by default, shared "
    "by all volumes on that host. Hosts without hugepages can run the library in TCP-only mode with regular memory, "
    "at a higher CPU cost.",
    "<b>Replication cost:</b> the client host sends each write to all R members of the PG, so its uplink carries "
    "R times the write bandwidth. This is the same as the remote Nexus, but the cost now falls on the compute host's "
    "NIC. Primary-copy offload (13.10) can reduce it to 1x later.",
])

h2("13.3 What Moves to the Client Host")
table([
    ["Responsibility", "Remote Nexus (Path B)", "Embedded Nexus (Path A)"],
    ["AES-256-XTS encryption", "On the Nexus node", "On the client host. DEKs fetched from KMS per lineage (13.7)"],
    ["CRC32C generation", "On the Nexus node", "On the client host (SSE4.2 / AVX2)"],
    ["Routing and fan-out", "On the Nexus node", "On the client host"],
    ["Per-tenant QoS", "Rate lease on the Nexus node", "Rate lease on the client host; storage nodes also enforce "
     "a per-tenant backstop so a modified client cannot exceed its share"],
    ["Write-intent bitmap", "Stored on replicas", "Unchanged (stored on replicas)"],
    ["Single-writer guarantee", "One active Nexus", "Volume lease + generation check on every storage node (13.6)"],
], [36 * mm, 50 * mm, W - 86 * mm])

h2("13.4 Virtual Machine Integration")
P("<b>Yes, VMs can use the direct path with no software inside the guest.</b> On KVM/QEMU hosts an SPDK "
  "<b>vhost-user-blk</b> target process runs on the hypervisor and links " + c("libnexus") + ". QEMU connects to "
  "it over a Unix socket and presents a standard <b>virtio-blk</b> disk to the guest. Every mainstream Linux and "
  "Windows guest already has a virtio-blk driver (Windows uses the standard virtio-win drivers). Data moves from "
  "guest memory to the storage nodes with zero copies: vhost-user shares guest memory with the SPDK process.")
table([
    ["Platform", "Path", "How it plugs in"],
    ["KVM / QEMU / libvirt", "A", "Disk of type " + c("vhostuser") + " pointing at the host's vhost socket; guest "
     "memory backed by shared hugepages (" + c("memoryBacking/hugepages") + ", " + c("access mode=shared") + ")"],
    ["OpenStack (Nova + Cinder)", "A", "Cinder volume driver + os-brick connector that asks the local agent to "
     "create the vhost socket; Nova attaches it as vhost-user-blk"],
    ["Proxmox VE", "A", "Storage plugin calling the agent; VM args use the vhost-user-blk device"],
    ["Kubernetes pods", "A", "CSI node plugin exposes a " + c("ublk") + " block device (or mounts a filesystem on it)"],
    ["KubeVirt VMs", "A or B", "Path A through a ublk block PVC (virtio-blk to the guest); Path B for unmodified "
     "clusters"],
    ["VMware ESXi", "B", "Native NVMe/TCP or iSCSI initiator to the remote Nexus; ANA for failover"],
    ["Hyper-V / Windows Server", "B", "Windows NVMe/TCP or iSCSI initiator to the remote Nexus"],
], [36 * mm, 14 * mm, W - 50 * mm])
bullets([
    "<b>Performance target:</b> the direct path removes one network hop (about 10-20 us on RDMA, 30-60 us on TCP) "
    "and one Nexus CPU pass. The goal for a 4 KB random write at QD1 on RDMA is 40-80 us end to end, versus "
    "60-110 us for Path B.",
    "<b>Host requirements:</b> Linux kernel 5.x+ for vhost-user-blk (6.0+ for ublk), hugepages for the vhost process "
    "and for VM memory, the storage agent, and network reach to the storage fabric.",
])

h2("13.5 VM Live Migration")
P("Live migration moves a running VM between hypervisors. Both hosts must never write the volume at the same time, "
  "so the hand-off is tied to QEMU's own migration steps:")
steps([
    "<b>Pre-copy:</b> the destination host's agent opens the volume in <i>standby</i> mode: it loads the PG map and "
    "connects to the storage nodes, but holds no lease and cannot write.",
    "<b>Switch-over:</b> when QEMU pauses the source VM, the source vhost process completes in-flight requests "
    "(vhost-user inflight tracking), calls " + c("nexus_freeze") + ", then " + c("nexus_close") + ", which releases "
    "the lease.",
    "<b>Lease transfer:</b> the destination acquires the lease with an etcd compare-and-swap, which raises the "
    "generation. Storage nodes learn the new generation before accepting I/O from it.",
    "<b>Resume:</b> the VM starts on the destination. The extra pause is typically 5-50 ms on top of QEMU's normal "
    "switch-over time.",
    "<b>Failure:</b> if the source host dies mid-migration, its lease expires (TTL) or is revoked by the control "
    "plane. Any late writes from it carry the old generation and are rejected.",
])

h2("13.6 Volume Lease &amp; Fencing")
bullets([
    "<b>One lease per volume</b> in etcd: " + c("/volumes/&lt;uuid&gt;/lease") + " = {holder, path A|B, generation, "
    "ttl}. Only the holder can write. The remote Nexus (Path B) uses the same lease, so the two paths can never be "
    "active for one volume at the same time.",
    "<b>Generation fencing:</b> every write and every in-sync-set change carries the lease generation. Storage nodes "
    "reject any request with a generation lower than the highest they have seen for that volume. This works over both "
    "RDMA and TCP and does not depend on host-side NVMe reservation support.",
    "<b>NVMe Persistent Reservations</b> (Section 10.1) remain on the internal fabric as a second layer: on lease "
    "takeover, the new holder preempts the old host's registration on every node hosting a PG.",
    "<b>TTL:</b> 10 s, renewed every 2 s. A holder that cannot renew stops issuing I/O before its TTL ends, so a "
    "partitioned host fails closed.",
])

h2("13.7 Security &amp; Trust Boundary")
bullets([
    "<b>Trusted:</b> the hypervisor or bare-metal host running the agent. It already sees all guest memory, so also "
    "holding the volume's DEK adds no new class of exposure. Hosts are admitted with a per-host certificate, and DEKs "
    "are released by KMS only for volumes scheduled on that host, and only while it holds the lease.",
    "<b>Untrusted:</b> guests and pods. The library never runs inside a guest or a tenant container; guests see only "
    "virtio-blk or a ublk device.",
    "<b>Keys in memory only:</b> DEKs live in locked (" + c("mlock") + ") hugepage memory, are never written to disk, "
    "and are wiped on " + c("nexus_close") + " or lease loss.",
    "<b>Fabric access:</b> client hosts reach storage nodes over TLS 1.3 PSK (NVMe/TCP) or a dedicated RDMA VLAN. "
    "Storage nodes accept a host only for volumes whose lease it holds.",
])

h2("13.8 ANA Multipath for the Remote Nexus (Path B)")
P("NVMe <b>Asymmetric Namespace Access (ANA)</b> lets a host see one namespace through several controllers and "
  "tells it which path to use. It provides <b>failover, not per-piece routing</b>: the host still sends all I/O "
  "through one controller. v4.3 uses it as follows:")
bullets([
    "Each Path B volume is exported by two Nexus instances on different nodes, in one ANA group. The lease holder "
    "reports <i>optimized</i>; the standby reports <i>inaccessible</i> and rejects I/O.",
    "When the active Nexus fails, the control plane moves the lease to the standby (generation +1). The standby "
    "replays write-intent bitmaps (5.6), switches its ANA state to <i>optimized</i> and raises an ANA change event. "
    "The host's native multipath (Linux " + c("nvme-multipath") + ", ESXi HPP, Windows MPIO) retries in-flight I/O.",
    "Target failover time: 3-10 s, within default host I/O timeouts. iSCSI uses the equivalent ALUA mechanism.",
    "Active-active (both Nexus instances writing) is <b>not</b> supported: it would need cross-Nexus write ordering.",
])

h2("13.9 Effort &amp; Phasing")
table([
    ["Work item", "Effort (3-5 Eng)", "Depends on"],
    ["libnexus build, bdev wrapper, agent socket API", "1-1.5 months", "Phase 2 Nexus"],
    ["vhost-user-blk and ublk front-ends; libvirt XML", "1-1.5 months", "libnexus"],
    ["Volume lease, generation fencing on storage nodes", "1-1.5 months", "Phase 2 control plane"],
    ["Live-migration hand-off and tests", "1 month", "Lease"],
    ["OpenStack Cinder/os-brick, Proxmox plugin, CSI ublk mode", "1-1.5 months", "Front-ends"],
    ["ANA standby Nexus (Path B)", "1 month", "Lease"],
    ["<b>Total (Phase 5)</b>", "<b>5-8 months</b>", "After Phase 3; parallel with Phase 4"],
], [W - 76 * mm, 36 * mm, 40 * mm])

h2("13.10 Remaining Future Work")
bullets([
    "<b>Primary-copy offload:</b> the client sends each write once to the PG primary, which replicates to the other "
    "members. This cuts client uplink cost from R times to 1 time, but makes each PG primary a write-ordering leader "
    "with its own fencing. Deferred until compute-host NIC bandwidth becomes the measured limit.",
    "<b>Client-side erasure coding:</b> computing EC parity (11.4) in libnexus on the client. Deferred until EC is "
    "proven on the remote path.",
    "<b>Multi-writer volumes</b> (clustered filesystems on shared block) are out of scope; use RWX (Section 7).",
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
                      bottomMargin=22 * mm, title="Custom C / SPDK Distributed Storage Engine - v4.3 Master",
                      author="Architecture Team", subject="Low-level architecture & design specification")
frame = Frame(doc.leftMargin, doc.bottomMargin, doc.width, doc.height, id="f")
doc.addPageTemplates([PageTemplate(id="p", frames=[frame])])
doc.build(story, canvasmaker=NumberedCanvas)
print("written", OUT)
