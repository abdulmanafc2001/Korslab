package disks

import (
	"bufio"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"

	"korslab/controlplane/internal/schema"
)

// Policy says which disks of a node Korslab may consider. A disk that fails it is listed
// as ineligible without being opened.
type Policy struct {
	Tiers   []string       // allowed tiers (nvme, ssd, hdd); empty: all
	MinSize uint64         // bytes; 0: no minimum
	MaxSize uint64         // bytes; 0: no maximum
	Model   *regexp.Regexp // model must match; nil: any
	ByID    []string       // glob patterns over /dev/disk/by-id names; empty: any
}

// MinDiskBytes is the smallest disk Korslab formats (a few slabs past its metadata).
const MinDiskBytes = 1 << 30

// Scanner reads a node's devices. The roots are fields so tests can point them at a
// fake sysfs and image files.
type Scanner struct {
	SysBlock  string // /sys/block
	DevDir    string // /dev
	ByIDDir   string // /dev/disk/by-id
	MountInfo string // /proc/self/mountinfo
	Swaps     string // /proc/swaps
	Policy    Policy
	Now       func() time.Time
}

// Host is the scanner of the real machine.
func Host(p Policy) *Scanner {
	return &Scanner{SysBlock: "/sys/block", DevDir: "/dev", ByIDDir: "/dev/disk/by-id",
		MountInfo: "/proc/self/mountinfo", Swaps: "/proc/swaps", Policy: p}
}

// skipped: virtual, optical, network and stacked devices never hold a pool disk.
var skipPrefix = []string{"loop", "ram", "zram", "dm-", "md", "sr", "fd", "nbd", "rbd", "drbd", "zd", "pmem"}

var nvmePath = regexp.MustCompile(`^nvme\d+c\d+n\d+$`) // hidden multipath controller path

// Scan lists the node's disks with a state and reason each.
func (s *Scanner) Scan(node string) ([]schema.Disk, error) {
	ents, err := os.ReadDir(s.SysBlock)
	if err != nil {
		return nil, err
	}
	mounts, err := s.mountedDevs()
	if err != nil {
		return nil, err
	}
	swaps := s.swapDevs()
	byID := s.byIDLinks()
	now := time.Now
	if s.Now != nil {
		now = s.Now
	}
	var out []schema.Disk
	for _, e := range ents {
		name := e.Name()
		if slices.ContainsFunc(skipPrefix, func(p string) bool { return strings.HasPrefix(name, p) }) ||
			nvmePath.MatchString(name) {
			continue
		}
		sys := filepath.Join(s.SysBlock, name)
		sectors := readUint(filepath.Join(sys, "size"))
		if sectors == 0 || readUint(filepath.Join(sys, "removable")) == 1 {
			continue
		}
		d := schema.Disk{
			Node: node, Name: name, Path: filepath.Join(s.DevDir, name), ByID: byID[name],
			Model:      readStr(filepath.Join(sys, "device", "model")),
			Serial:     firstStr(filepath.Join(sys, "device", "serial"), filepath.Join(sys, "serial")),
			SizeBytes:  sectors * 512,
			Rotational: readUint(filepath.Join(sys, "queue", "rotational")) == 1,
			Seen:       now().UTC(),
		}
		switch {
		case strings.HasPrefix(name, "nvme"):
			d.Tier = "nvme"
		case d.Rotational:
			d.Tier = "hdd"
		default:
			d.Tier = "ssd"
		}
		d.ID = stableID(d, readStr(filepath.Join(sys, "wwid")), readStr(filepath.Join(sys, "device", "wwid")))
		d.State, d.Reason = schema.DiskIneligible, ""
		if r := s.inUse(sys, name, mounts, swaps); r != "" {
			d.Reason = r
		} else if r := s.filter(d); r != "" {
			d.Reason = r
		} else {
			s.probe(&d)
		}
		out = append(out, d)
	}
	return out, nil
}

// inUse: holders, partitions, mounts and swap, all from sysfs and /proc.
func (s *Scanner) inUse(sys, name string, mounts map[string]string, swaps map[string]bool) string {
	if h, _ := os.ReadDir(filepath.Join(sys, "holders")); len(h) > 0 {
		var hs []string
		for _, x := range h {
			hs = append(hs, x.Name())
		}
		return "held by " + strings.Join(hs, ", ") + " (device-mapper, LVM or RAID)"
	}
	devs := map[string]string{readStr(filepath.Join(sys, "dev")): name}
	var parts []string
	ents, _ := os.ReadDir(sys)
	for _, e := range ents {
		if _, err := os.Stat(filepath.Join(sys, e.Name(), "partition")); err == nil {
			parts = append(parts, e.Name())
			devs[readStr(filepath.Join(sys, e.Name(), "dev"))] = e.Name()
		}
	}
	for mm, n := range devs {
		if mm != "" && mounts[mm] != "" {
			return fmt.Sprintf("%s is mounted on %s", n, mounts[mm])
		}
		if swaps[n] {
			return n + " is in use as swap"
		}
	}
	if len(parts) > 0 {
		slices.Sort(parts)
		return "has partitions: " + strings.Join(parts, ", ")
	}
	return ""
}

func (s *Scanner) filter(d schema.Disk) string {
	p := s.Policy
	switch {
	case len(p.Tiers) > 0 && !slices.Contains(p.Tiers, d.Tier):
		return fmt.Sprintf("filter: tier %s not in %v", d.Tier, p.Tiers)
	case d.SizeBytes < max(p.MinSize, MinDiskBytes):
		return fmt.Sprintf("filter: %d bytes, below the minimum %d", d.SizeBytes, max(p.MinSize, MinDiskBytes))
	case p.MaxSize > 0 && d.SizeBytes > p.MaxSize:
		return fmt.Sprintf("filter: %d bytes, above the maximum %d", d.SizeBytes, p.MaxSize)
	case p.Model != nil && !p.Model.MatchString(d.Model):
		return fmt.Sprintf("filter: model %q does not match %s", d.Model, p.Model)
	}
	if len(p.ByID) > 0 && !slices.ContainsFunc(d.ByID, func(id string) bool {
		return slices.ContainsFunc(p.ByID, func(g string) bool { ok, _ := filepath.Match(g, id); return ok })
	}) {
		return "filter: no /dev/disk/by-id name matches the allow-list"
	}
	return ""
}

// probe reads the device (read-only, never exclusive) and sets the state.
func (s *Scanner) probe(d *schema.Disk) {
	f, err := os.Open(d.Path)
	if err != nil {
		d.Reason = "cannot open: " + err.Error()
		return
	}
	defer f.Close()
	c, err := Probe(f, int64(d.SizeBytes))
	switch {
	case err != nil:
		d.Reason = "cannot read: " + err.Error()
	case c.Korslab:
		d.State, d.PoolUUID, d.PoolDiskID = schema.DiskMember, c.PoolUUID, c.DiskID
		d.Reason = fmt.Sprintf("Korslab pool %s, disk %d", c.PoolUUID, c.DiskID)
	case c.Empty:
		d.State = schema.DiskEligible
	default:
		d.Reason = "not empty: " + c.What
	}
}

// mountedDevs maps "major:minor" to a mount point.
func (s *Scanner) mountedDevs() (map[string]string, error) {
	m := map[string]string{}
	f, err := os.Open(s.MountInfo)
	if err != nil {
		return nil, fmt.Errorf("mounts: %w", err)
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 64<<10), 1<<20)
	for sc.Scan() {
		f := strings.Fields(sc.Text())
		if len(f) >= 5 {
			m[f[2]] = f[4]
		}
	}
	return m, sc.Err()
}

func (s *Scanner) swapDevs() map[string]bool {
	m := map[string]bool{}
	b, _ := os.ReadFile(s.Swaps)
	for _, l := range strings.Split(string(b), "\n")[1:] {
		if f := strings.Fields(l); len(f) > 0 {
			m[filepath.Base(f[0])] = true
		}
	}
	return m
}

// byIDLinks maps a kernel name to its /dev/disk/by-id names (whole disks only).
func (s *Scanner) byIDLinks() map[string][]string {
	m := map[string][]string{}
	ents, _ := os.ReadDir(s.ByIDDir)
	for _, e := range ents {
		if strings.Contains(e.Name(), "-part") {
			continue
		}
		if t, err := os.Readlink(filepath.Join(s.ByIDDir, e.Name())); err == nil {
			m[filepath.Base(t)] = append(m[filepath.Base(t)], e.Name())
		}
	}
	return m
}

// stableID prefers a WWN / NVMe EUI, then a model+serial, then the kernel name.
func stableID(d schema.Disk, wwids ...string) string {
	for _, id := range d.ByID {
		if strings.HasPrefix(id, "wwn-") || strings.HasPrefix(id, "nvme-eui.") {
			return sanitize(id)
		}
	}
	for _, w := range wwids {
		if w != "" {
			return sanitize(w)
		}
	}
	if d.Serial != "" {
		return sanitize(d.Model + "_" + d.Serial)
	}
	return d.Name
}

func sanitize(s string) string {
	b := []byte(strings.TrimSpace(s))
	for i, c := range b {
		if !(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '-' || c == '_' || c == '.') {
			b[i] = '_'
		}
	}
	if len(b) > 64 {
		b = b[len(b)-64:]
	}
	return string(b)
}

func readStr(p string) string {
	b, _ := os.ReadFile(p)
	return strings.TrimSpace(string(b))
}

func firstStr(ps ...string) string {
	for _, p := range ps {
		if s := readStr(p); s != "" {
			return s
		}
	}
	return ""
}

func readUint(p string) uint64 {
	v, _ := strconv.ParseUint(readStr(p), 10, 64)
	return v
}

// ParseSize reads "512MiB", "100GiB", "4TB", "1e9" or plain bytes; "" is 0.
func ParseSize(s string) (uint64, error) {
	s = strings.TrimSpace(s)
	if s == "" {
		return 0, nil
	}
	units := []struct {
		suf string
		mul float64
	}{{"KiB", 1 << 10}, {"MiB", 1 << 20}, {"GiB", 1 << 30}, {"TiB", 1 << 40},
		{"KB", 1e3}, {"MB", 1e6}, {"GB", 1e9}, {"TB", 1e12}, {"B", 1}}
	mul := 1.0
	for _, u := range units {
		if strings.HasSuffix(s, u.suf) {
			s, mul = strings.TrimSpace(strings.TrimSuffix(s, u.suf)), u.mul
			break
		}
	}
	v, err := strconv.ParseFloat(s, 64)
	if err != nil || v < 0 {
		return 0, fmt.Errorf("size %q: want a number with an optional unit (GiB, TB, ...)", s)
	}
	return uint64(v * mul), nil
}
