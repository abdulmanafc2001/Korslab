package disks

import (
	"encoding/binary"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"testing"

	"korslab/controlplane/internal/schema"
)

const gib = int64(1) << 30

// image makes a sparse file of size bytes with the given byte strings at offsets
// (negative: from the end).
func image(t *testing.T, path string, size int64, at map[int64][]byte) string {
	t.Helper()
	f, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	if err := f.Truncate(size); err != nil {
		t.Fatal(err)
	}
	for off, b := range at {
		if off < 0 {
			off += size
		}
		if _, err := f.WriteAt(b, off); err != nil {
			t.Fatal(err)
		}
	}
	return path
}

func korslabSB(disk uint16) []byte {
	b := make([]byte, 4096)
	binary.LittleEndian.PutUint64(b, KorslabMagic)
	for i := range 16 {
		b[16+i] = byte(0xa0 + i)
	}
	binary.LittleEndian.PutUint16(b[48:], disk)
	b[50] = 2
	return b
}

func probeFile(t *testing.T, path string) Content {
	t.Helper()
	f, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	st, _ := f.Stat()
	c, err := Probe(f, st.Size())
	if err != nil {
		t.Fatal(err)
	}
	return c
}

func TestProbeSignatures(t *testing.T) {
	dir := t.TempDir()
	size := 4 * gib
	md := (size &^ (64<<10 - 1)) - 64<<10
	cases := []struct {
		name string
		at   map[int64][]byte
		want string // "" empty, "korslab", or a substring of What
	}{
		{"empty", nil, ""},
		{"data-in-the-middle", map[int64][]byte{size / 2: []byte("x")}, ""}, // only the ends are read
		{"luks", map[int64][]byte{0: []byte("LUKS\xba\xbe")}, "LUKS"},
		{"xfs", map[int64][]byte{0: []byte("XFSB")}, "XFS"},
		{"bluestore", map[int64][]byte{0: []byte("bluestore block device\n")}, "BlueStore"},
		{"ext4", map[int64][]byte{1080: {0x53, 0xef}}, "ext2/3/4"},
		{"btrfs", map[int64][]byte{65600: []byte("_BHRfS_M")}, "Btrfs"},
		{"lvm", map[int64][]byte{512: []byte("LABELONE")}, "LVM"},
		{"swap", map[int64][]byte{4086: []byte("SWAPSPACE2")}, "swap"},
		{"ntfs", map[int64][]byte{3: []byte("NTFS    ")}, "NTFS"},
		{"mbr", map[int64][]byte{510: {0x55, 0xaa}}, "MBR"},
		{"gpt", map[int64][]byte{512: []byte("EFI PART")}, "GPT"},
		{"gpt-backup-only", map[int64][]byte{-512: []byte("EFI PART")}, "GPT partition table (backup)"},
		{"md-1.2", map[int64][]byte{4096: {0xfc, 0x4e, 0x2b, 0xa9}}, "md RAID member (1.2)"},
		{"md-0.90", map[int64][]byte{md: {0xfc, 0x4e, 0x2b, 0xa9}}, "md RAID member (0.90/1.0)"},
		{"junk-head", map[int64][]byte{777: {1}}, "unrecognized data at byte 777"},
		{"junk-tail", map[int64][]byte{-1: {1}}, fmt.Sprintf("unrecognized data at byte %d", size-1)},
		{"korslab", map[int64][]byte{0: korslabSB(3)}, "korslab"},
		{"korslab-backup-only", map[int64][]byte{-4096: korslabSB(4)}, "korslab"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			c := probeFile(t, image(t, filepath.Join(dir, tc.name), size, tc.at))
			switch tc.want {
			case "":
				if !c.Empty || c.Korslab {
					t.Fatalf("want empty, got %+v", c)
				}
			case "korslab":
				if !c.Korslab || c.Empty || c.PoolUUID != "a0a1a2a3-a4a5-a6a7-a8a9-aaabacadaeaf" || c.Tier != 2 {
					t.Fatalf("want a Korslab disk, got %+v", c)
				}
			default:
				if c.Empty || c.Korslab || !strings.Contains(c.What, tc.want) {
					t.Fatalf("want %q, got %+v", tc.want, c)
				}
			}
		})
	}
	// Smaller than the probe span on each end: both reads overlap, still correct.
	if c := probeFile(t, image(t, filepath.Join(dir, "tiny"), 4096, nil)); !c.Empty {
		t.Fatalf("tiny empty image: %+v", c)
	}
}

// TestProbeRealTools formats images with the real tools when the machine has them.
func TestProbeRealTools(t *testing.T) {
	dir := t.TempDir()
	tools := []struct {
		bin  string
		args []string
		want string
	}{
		{"mkfs.ext4", []string{"-q", "-F"}, "ext2/3/4"},
		{"mkfs.xfs", []string{"-q", "-f"}, "XFS"},
		{"mkfs.btrfs", []string{"-q", "-f"}, "Btrfs"},
		{"mkswap", nil, "swap"},
		{"mkfs.vfat", nil, "FAT"},
		{"sgdisk", []string{"-o"}, "GPT"},
	}
	ran := 0
	for _, tl := range tools {
		if _, err := exec.LookPath(tl.bin); err != nil {
			continue
		}
		p := image(t, filepath.Join(dir, tl.bin), gib, nil)
		if out, err := exec.Command(tl.bin, append(tl.args, p)...).CombinedOutput(); err != nil {
			t.Logf("%s: %v: %s", tl.bin, err, out)
			continue
		}
		ran++
		if c := probeFile(t, p); c.Empty || !strings.Contains(c.What, tl.want) {
			t.Errorf("%s image: got %+v, want %q", tl.bin, c, tl.want)
		}
	}
	t.Logf("%d real formatting tools tried", ran)
}

// fakeHost builds a sysfs/dev tree. Each disk is name -> spec.
type fakeDisk struct {
	size     int64 // bytes; the dev file is an image of this size unless noDev
	rot, rem bool
	model    string
	serial   string
	dev      string // major:minor
	holders  []string
	parts    []string
	at       map[int64][]byte
	byID     []string
	noDev    bool
}

func fakeHost(t *testing.T, disks map[string]fakeDisk, mountinfo, swaps string) *Scanner {
	t.Helper()
	r := t.TempDir()
	s := &Scanner{SysBlock: filepath.Join(r, "sys/block"), DevDir: filepath.Join(r, "dev"),
		ByIDDir: filepath.Join(r, "dev/disk/by-id"), MountInfo: filepath.Join(r, "mountinfo"),
		Swaps: filepath.Join(r, "swaps")}
	for _, d := range []string{s.SysBlock, s.ByIDDir} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	w := func(p, v string) {
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, []byte(v+"\n"), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	b := func(v bool) string {
		if v {
			return "1"
		}
		return "0"
	}
	for name, d := range disks {
		sys := filepath.Join(s.SysBlock, name)
		w(filepath.Join(sys, "size"), fmt.Sprint(d.size/512))
		w(filepath.Join(sys, "removable"), b(d.rem))
		w(filepath.Join(sys, "queue/rotational"), b(d.rot))
		w(filepath.Join(sys, "dev"), d.dev)
		if d.model != "" {
			w(filepath.Join(sys, "device/model"), d.model)
		}
		if d.serial != "" {
			w(filepath.Join(sys, "device/serial"), d.serial)
		}
		if err := os.MkdirAll(filepath.Join(sys, "holders"), 0o755); err != nil {
			t.Fatal(err)
		}
		for _, h := range d.holders {
			w(filepath.Join(sys, "holders", h, "x"), "")
		}
		for i, p := range d.parts {
			w(filepath.Join(sys, p, "partition"), fmt.Sprint(i+1))
			var maj, mnr int
			fmt.Sscanf(d.dev, "%d:%d", &maj, &mnr)
			w(filepath.Join(sys, p, "dev"), fmt.Sprintf("%d:%d", maj, mnr+i+1))
		}
		for _, id := range d.byID {
			if err := os.Symlink("../../"+name, filepath.Join(s.ByIDDir, id)); err != nil {
				t.Fatal(err)
			}
		}
		if !d.noDev {
			image(t, filepath.Join(s.DevDir, name), d.size, d.at)
		}
	}
	w(s.MountInfo, mountinfo)
	w(s.Swaps, "Filename\tType\tSize\tUsed\tPriority\n"+swaps)
	return s
}

func byName(ds []schema.Disk) map[string]schema.Disk {
	m := map[string]schema.Disk{}
	for _, d := range ds {
		m[d.Name] = d
	}
	return m
}

func TestScan(t *testing.T) {
	s := fakeHost(t, map[string]fakeDisk{
		"sda":       {size: 100 * gib, dev: "8:0", holders: []string{"dm-0"}, noDev: true},
		"sdb":       {size: 100 * gib, dev: "8:16", parts: []string{"sdb1", "sdb2"}, noDev: true},
		"sdc":       {size: 100 * gib, dev: "8:32", noDev: true},
		"sdd":       {size: 4 * gib, dev: "8:48", rot: true, model: "HDD 4T", serial: "S1"},
		"nvme0n1":   {size: 8 * gib, dev: "259:0", byID: []string{"nvme-eui.0011", "nvme-Model_X_123"}},
		"sde":       {size: 4 * gib, dev: "8:64", at: map[int64][]byte{1080: {0x53, 0xef}}},
		"sdf":       {size: 4 * gib, dev: "8:80", at: map[int64][]byte{0: korslabSB(2), -4096: korslabSB(2)}},
		"sdg":       {size: 512 << 20, dev: "8:96", noDev: true},
		"sdh":       {size: 4 * gib, dev: "8:112", rem: true, noDev: true},
		"sdi":       {size: 4 * gib, dev: "8:128", noDev: true},
		"sdj":       {size: 4 * gib, dev: "8:144", parts: []string{"sdj1"}, noDev: true},
		"loop0":     {size: 4 * gib, dev: "7:0", noDev: true},
		"sr0":       {size: 4 * gib, dev: "11:0", noDev: true},
		"dm-0":      {size: 4 * gib, dev: "253:0", noDev: true},
		"nvme0c0n1": {size: 4 * gib, dev: "259:9", noDev: true},
	},
		"25 1 8:32 / /var/lib/data rw - ext4 /dev/sdc rw\n26 1 8:145 / /mnt/x rw - xfs /dev/sdj1 rw\n",
		"/dev/sdi\tpartition\t4194300\t0\t-2\n")
	ds, err := s.Scan("n1")
	if err != nil {
		t.Fatal(err)
	}
	got := byName(ds)
	for _, skip := range []string{"sdh", "loop0", "sr0", "dm-0", "nvme0c0n1"} {
		if _, ok := got[skip]; ok {
			t.Errorf("%s should not be listed", skip)
		}
	}
	want := map[string]struct{ state, reason string }{
		"sda":     {schema.DiskIneligible, "held by dm-0"},
		"sdb":     {schema.DiskIneligible, "has partitions: sdb1, sdb2"},
		"sdc":     {schema.DiskIneligible, "sdc is mounted on /var/lib/data"},
		"sdd":     {schema.DiskEligible, ""},
		"nvme0n1": {schema.DiskEligible, ""},
		"sde":     {schema.DiskIneligible, "not empty: ext2/3/4"},
		"sdf":     {schema.DiskMember, "Korslab pool a0a1a2a3"},
		"sdg":     {schema.DiskIneligible, "below the minimum"},
		"sdi":     {schema.DiskIneligible, "in use as swap"},
		"sdj":     {schema.DiskIneligible, "sdj1 is mounted on /mnt/x"},
	}
	if len(got) != len(want) {
		t.Errorf("listed %d disks, want %d", len(got), len(want))
	}
	for name, w := range want {
		d, ok := got[name]
		if !ok {
			t.Errorf("%s missing", name)
			continue
		}
		if d.State != w.state || !strings.Contains(d.Reason, w.reason) || (w.reason == "" && d.Reason != "") {
			t.Errorf("%s: %s %q, want %s %q", name, d.State, d.Reason, w.state, w.reason)
		}
	}
	if d := got["sdd"]; d.Tier != "hdd" || d.ID != "HDD_4T_S1" || d.SizeBytes != uint64(4*gib) || d.Node != "n1" {
		t.Errorf("sdd: %+v", d)
	}
	if d := got["nvme0n1"]; d.Tier != "nvme" || d.ID != "nvme-eui.0011" || len(d.ByID) != 2 {
		t.Errorf("nvme0n1: %+v", d)
	}
	if d := got["sde"]; d.Tier != "ssd" {
		t.Errorf("sde tier %s", d.Tier)
	}
	if d := got["sdf"]; d.PoolDiskID != 2 || d.PoolUUID == "" {
		t.Errorf("sdf: %+v", d)
	}
}

// TestScanPolicy: disks outside the filter are listed but never opened (their dev
// file is missing: opening it would report "cannot open").
func TestScanPolicy(t *testing.T) {
	s := fakeHost(t, map[string]fakeDisk{
		"sda":     {size: 4 * gib, dev: "8:0", rot: true, noDev: true},
		"sdb":     {size: 4 * gib, dev: "8:16", model: "Cheap", noDev: true},
		"sdc":     {size: 64 * gib, dev: "8:32", model: "Good", noDev: true},
		"sdd":     {size: 4 * gib, dev: "8:48", model: "Good", byID: []string{"wwn-0x5000"}, noDev: true},
		"nvme0n1": {size: 4 * gib, dev: "259:0", model: "Good", byID: []string{"nvme-eui.77"}},
	}, "", "")
	s.Policy = Policy{Tiers: []string{"nvme", "ssd"}, MaxSize: uint64(16 * gib), Model: regexp.MustCompile("^Good$"),
		ByID: []string{"nvme-eui.*"}}
	ds, err := s.Scan("n1")
	if err != nil {
		t.Fatal(err)
	}
	got := byName(ds)
	for name, reason := range map[string]string{
		"sda": "filter: tier hdd", "sdb": "filter: model", "sdc": "above the maximum", "sdd": "by-id",
	} {
		if d := got[name]; d.State != schema.DiskIneligible || !strings.Contains(d.Reason, reason) {
			t.Errorf("%s: %s %q, want %q", name, d.State, d.Reason, reason)
		}
	}
	if d := got["nvme0n1"]; d.State != schema.DiskEligible {
		t.Errorf("nvme0n1: %s %q", d.State, d.Reason)
	}
}

func TestParseUevent(t *testing.T) {
	msg := "add@/devices/pci0000:00/0000:00:1f.2/ata1/host0/target0:0:0/0:0:0:0/block/sdb\x00ACTION=add\x00" +
		"DEVPATH=/devices/.../block/sdb\x00SUBSYSTEM=block\x00DEVNAME=sdb\x00DEVTYPE=disk\x00SEQNUM=4711\x00"
	if a, d, ok := parseUevent([]byte(msg)); !ok || a != "add" || d != "sdb" {
		t.Fatalf("got %q %q %v", a, d, ok)
	}
	if _, _, ok := parseUevent([]byte("add@/devices/x/net/eth0\x00SUBSYSTEM=net\x00")); ok {
		t.Fatal("a net uevent was accepted")
	}
}

func TestParseSize(t *testing.T) {
	for in, want := range map[string]uint64{"": 0, "512": 512, "1GiB": 1 << 30, "1.5 TiB": 3 << 39, "4TB": 4e12, "100MB": 1e8} {
		if got, err := ParseSize(in); err != nil || got != want {
			t.Errorf("%q: %d %v, want %d", in, got, err, want)
		}
	}
	for _, bad := range []string{"x", "-1GiB", "GiB"} {
		if _, err := ParseSize(bad); err == nil {
			t.Errorf("%q accepted", bad)
		}
	}
}
