package agent

import (
	"bufio"
	"encoding/json"
	"fmt"
	"net"
	"os"
	"slices"
	"sync"
	"testing"
)

type fakeVol struct {
	Name     string
	SizeMB   uint64
	Snapshot bool
}

type fakeSub struct {
	AllowAnyHost bool
	Hosts        []string
	Model        string
	Secure       bool              // listener with TLS
	PSK          map[string]string // key name by host
	listening    bool
}

type fakeRvol struct {
	Generation     uint64
	SizeMB         uint64
	Frozen         bool
	Fenced         bool
	Etcd           bool
	Encrypted      bool
	KeyID          string
	DEK            string
	MaxIOPS        uint64
	MaxBytesPerSec uint64
	BurstIOPS      uint64
	PGs            [][]uint32 // pg_members at create; every member reported in sync
}

type fakeDP struct {
	t              *testing.T
	path           string
	ln             net.Listener
	mu             sync.Mutex
	vols           map[string]*fakeVol
	subs           map[string]*fakeSub
	rvols          map[string]*fakeRvol
	calls          []string
	closed         bool
	deletedWithKey map[string]bool
	nbds           map[string]string // device -> bdev (3.5)
	nbdNext        int
	conns          map[net.Conn]bool
	nbdRefused     map[string]bool // the kernel refuses these
	tlsKeys        map[string]string
	tlsPSK         string
	tlsAddrs       []string
}

func startFakeDP(t *testing.T) *fakeDP {
	t.Helper()
	dir := t.TempDir()
	path := dir + "/dp.sock"
	ln, err := net.Listen("unix", path)
	if err != nil {
		t.Fatal(err)
	}
	f := &fakeDP{t: t, path: path, ln: ln, vols: map[string]*fakeVol{}, subs: map[string]*fakeSub{},
		rvols: map[string]*fakeRvol{}, deletedWithKey: map[string]bool{}}
	go f.serve()
	t.Cleanup(func() {
		f.mu.Lock()
		f.closed = true
		f.mu.Unlock()
		ln.Close()
		os.Remove(path)
	})
	return f
}

func (f *fakeDP) serve() {
	for {
		conn, err := f.ln.Accept()
		if err != nil {
			return
		}
		go f.handle(conn)
	}
}

// dropConns ends every open connection: the data plane's process ended.
func (f *fakeDP) dropConns() {
	f.mu.Lock()
	defer f.mu.Unlock()
	for c := range f.conns {
		c.Close()
	}
}

func (f *fakeDP) handle(conn net.Conn) {
	f.mu.Lock()
	if f.conns == nil {
		f.conns = map[net.Conn]bool{}
	}
	f.conns[conn] = true
	f.mu.Unlock()
	defer func() {
		f.mu.Lock()
		delete(f.conns, conn)
		f.mu.Unlock()
		conn.Close()
	}()
	for {
		line, err := bufio.NewReader(conn).ReadBytes('\n')
		if err != nil {
			return
		}
		var req struct {
			ID     uint64          `json:"id"`
			Method string          `json:"method"`
			Params json.RawMessage `json:"params"`
		}
		if err := json.Unmarshal(line, &req); err != nil {
			return
		}
		result, rpcErr := f.call(req.Method, req.Params)
		resp := map[string]any{"jsonrpc": "2.0", "id": req.ID}
		if rpcErr != nil {
			resp["error"] = map[string]any{"code": rpcErr.code, "message": rpcErr.msg}
		} else {
			resp["result"] = result
		}
		b, _ := json.Marshal(resp)
		if _, err := conn.Write(append(b, '\n')); err != nil {
			return
		}
	}
}

type fakeRPCErr struct {
	code int
	msg  string
}

func (f *fakeDP) call(method string, raw json.RawMessage) (any, *fakeRPCErr) {
	var p map[string]any
	if len(raw) > 0 {
		_ = json.Unmarshal(raw, &p)
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	f.calls = append(f.calls, method)
	str := func(k string) string { s, _ := p[k].(string); return s }
	num := func(k string) uint64 {
		switch v := p[k].(type) {
		case float64:
			return uint64(v)
		case int:
			return uint64(v)
		}
		return 0
	}
	boolv := func(k string) bool { b, _ := p[k].(bool); return b }
	enoent := func() (any, *fakeRPCErr) { return nil, &fakeRPCErr{-2, "No such file or directory"} }

	switch method {
	case "nbd_start_disk":
		if _, ok := f.rvols[str("bdev_name")]; !ok {
			return enoent()
		}
		if f.nbds == nil {
			f.nbds = map[string]string{}
		}
		dev := str("nbd_device")
		if dev == "" {
			dev = fmt.Sprintf("/dev/nbd%d", f.nbdNext)
		}
		if f.nbdRefused[dev] || f.nbds[dev] != "" {
			return nil, &fakeRPCErr{-22, "Invalid argument"}
		}
		f.nbdNext = max(f.nbdNext, int(dev[len(dev)-1]-'0')+1)
		f.nbds[dev] = str("bdev_name")
		return dev, nil
	case "nbd_get_disks":
		out := []map[string]any{}
		for dev, b := range f.nbds {
			out = append(out, map[string]any{"nbd_device": dev, "bdev_name": b})
		}
		return out, nil
	case "nbd_stop_disk":
		if _, ok := f.nbds[str("nbd_device")]; !ok {
			return enoent()
		}
		delete(f.nbds, str("nbd_device"))
		return true, nil
	case "spdk_get_version":
		return map[string]any{"version": "fake"}, nil
	case "nvx_pool_info":
		return map[string]any{"uuid": "p", "ndisks": 1, "extents_total": 256, "extents_used": 16,
			"journal_used_blocks": 1, "journal_ring_blocks": 4, "reads": 11, "writes": 22,
			"disks": []any{map[string]any{"disk_id": 0, "path": "/dev/fake", "tier": "nvme",
				"extents_total": 256, "extents_used": 16, "state": "active", "read_ios": 5, "write_ios": 6}}}, nil
	case "nvx_pr_config":
		return true, nil
	case "nvx_vol_list":
		out := make([]map[string]any, 0, len(f.vols))
		for _, v := range f.vols {
			out = append(out, map[string]any{"name": v.Name, "size_mb": v.SizeMB, "snapshot": v.Snapshot})
		}
		return out, nil
	case "nvmf_get_transports":
		return []map[string]any{{"trtype": "TCP"}}, nil
	case "nvmf_get_subsystems":
		out := make([]map[string]any, 0, len(f.subs))
		for nqn, s := range f.subs {
			hosts := make([]map[string]any, 0, len(s.Hosts))
			for _, h := range s.Hosts {
				hosts = append(hosts, map[string]any{"nqn": h})
			}
			out = append(out, map[string]any{"nqn": nqn, "allow_any_host": s.AllowAnyHost, "hosts": hosts,
				"model_number": s.Model})
		}
		return out, nil
	case "nvmf_create_subsystem":
		nqn := str("nqn")
		if _, ok := f.subs[nqn]; ok {
			return nil, &fakeRPCErr{-17, "File exists"}
		}
		f.subs[nqn] = &fakeSub{AllowAnyHost: boolv("allow_any_host"), Model: str("model_number"), PSK: map[string]string{}}
		return true, nil
	case "nvmf_delete_subsystem":
		delete(f.subs, str("nqn"))
		return true, nil
	case "nvx_tls_set_key":
		if f.tlsKeys == nil {
			f.tlsKeys = map[string]string{}
		}
		if old, ok := f.tlsKeys[str("name")]; ok && old != str("psk") {
			return nil, &fakeRPCErr{-17, "File exists"}
		}
		f.tlsKeys[str("name")] = str("psk")
		return true, nil
	case "nvx_tls_config":
		f.tlsPSK, f.tlsAddrs = str("psk"), nil
		for _, x := range p["addrs"].([]any) {
			f.tlsAddrs = append(f.tlsAddrs, x.(string))
		}
		return true, nil
	case "nvmf_subsystem_add_ns":
		if _, ok := f.subs[str("nqn")]; !ok {
			return enoent()
		}
		return true, nil
	case "nvmf_subsystem_add_listener":
		s, ok := f.subs[str("nqn")]
		if !ok {
			return enoent()
		}
		if boolv("secure_channel") && s.AllowAnyHost {
			return nil, &fakeRPCErr{-32602, "Cannot establish secure channel, when 'allow_any_host' is set"}
		}
		for nqn, o := range f.subs { // one socket type per address, as in SPDK
			if nqn != str("nqn") && o.listening && o.Secure != boolv("secure_channel") {
				return nil, &fakeRPCErr{-32602, "Invalid parameters"}
			}
		}
		s.Secure, s.listening = boolv("secure_channel"), true
		return true, nil
	case "nvmf_subsystem_add_host":
		s, ok := f.subs[str("nqn")]
		if !ok {
			return enoent()
		}
		h := str("host")
		if !slices.Contains(s.Hosts, h) {
			s.Hosts = append(s.Hosts, h)
			slices.Sort(s.Hosts)
		}
		if psk := str("psk"); psk != "" {
			if f.tlsKeys[psk] == "" {
				return nil, &fakeRPCErr{-32602, "key does not exist"}
			}
			if s.PSK == nil {
				s.PSK = map[string]string{}
			}
			s.PSK[h] = psk
		}
		return true, nil
	case "nvmf_subsystem_remove_host":
		s, ok := f.subs[str("nqn")]
		if !ok {
			return enoent()
		}
		s.Hosts = slices.DeleteFunc(s.Hosts, func(x string) bool { return x == str("host") })
		return true, nil
	case "nvmf_subsystem_allow_any_host":
		s, ok := f.subs[str("nqn")]
		if !ok {
			return enoent()
		}
		s.AllowAnyHost = boolv("allow_any_host")
		return true, nil
	case "nvx_vol_create":
		name := str("name")
		if _, ok := f.vols[name]; ok {
			return nil, &fakeRPCErr{-17, "File exists"}
		}
		f.vols[name] = &fakeVol{Name: name, SizeMB: num("size_mb")}
		return true, nil
	case "nvx_vol_grow":
		v, ok := f.vols[str("name")]
		if !ok {
			return enoent()
		}
		if num("size_mb") > v.SizeMB {
			v.SizeMB = num("size_mb")
		}
		return true, nil
	case "nvx_vol_snapshot":
		src, ok := f.vols[str("volume")]
		if !ok || src.Snapshot {
			return enoent()
		}
		name := str("name")
		if _, ok := f.vols[name]; ok {
			return nil, &fakeRPCErr{-17, "File exists"}
		}
		f.vols[name] = &fakeVol{Name: name, SizeMB: src.SizeMB, Snapshot: true}
		return true, nil
	case "nvx_vol_clone":
		snap, ok := f.vols[str("snapshot")]
		if !ok || !snap.Snapshot {
			return enoent()
		}
		name := str("name")
		if _, ok := f.vols[name]; ok {
			return nil, &fakeRPCErr{-17, "File exists"}
		}
		f.vols[name] = &fakeVol{Name: name, SizeMB: snap.SizeMB}
		return true, nil
	case "nvx_vol_delete":
		delete(f.vols, str("name"))
		return true, nil
	case "nvx_rvol_create":
		name := str("name")
		f.rvols[name] = &fakeRvol{Generation: num("generation"), SizeMB: num("size_mb"), Etcd: true,
			Encrypted: boolv("encrypted"), KeyID: str("key_id"), DEK: str("dek"),
			MaxIOPS: num("max_iops"), MaxBytesPerSec: num("max_bytes_per_sec"), BurstIOPS: num("burst_iops")}
		if pgs, ok := p["pg_members"].([]any); ok {
			for _, pg := range pgs {
				var ids []uint32
				for _, id := range pg.([]any) {
					ids = append(ids, uint32(id.(float64)))
				}
				f.rvols[name].PGs = append(f.rvols[name].PGs, ids)
			}
		}
		return true, nil
	case "nvx_rvol_info":
		r, ok := f.rvols[str("name")]
		if !ok {
			return enoent()
		}
		return map[string]any{"generation": r.Generation, "size_mb": r.SizeMB, "frozen": r.Frozen,
			"fenced": r.Fenced, "etcd": r.Etcd, "encrypted": r.Encrypted, "key_id": r.KeyID,
			"pgs":   fakePGInfo(r.PGs),
			"stats": map[string]any{"member_writes": 30, "ejections": 1, "rebuild_bytes": 4096},
			"qos":   map[string]any{"max_iops": r.MaxIOPS, "throttled_ops": 2, "wait_ns": 1500000000},
			"latency": map[string]any{
				"bounds_us": []uint64{50, 100, 250, 500, 1000, 2500, 5000, 10000, 25000, 50000, 100000, 250000, 500000, 1000000, 5000000},
				"read":      fakeLat(7, 3),
				"write":     fakeLat(10, 5),
				"flush":     fakeLat(1, 0),
			}}, nil
	case "nvx_rvol_qos":
		r, ok := f.rvols[str("name")]
		if !ok {
			return enoent()
		}
		r.MaxIOPS, r.MaxBytesPerSec, r.BurstIOPS = num("max_iops"), num("max_bytes_per_sec"), num("burst_iops")
		return true, nil
	case "nvx_rvol_delete":
		name := str("name")
		if r, ok := f.rvols[name]; ok {
			if r.DEK != "" {
				f.deletedWithKey[name] = true
			}
			r.DEK = ""
			delete(f.rvols, name)
		}
		return true, nil
	case "nvx_rvol_grow":
		r, ok := f.rvols[str("name")]
		if !ok {
			return enoent()
		}
		if num("size_mb") > r.SizeMB {
			r.SizeMB = num("size_mb")
		}
		return true, nil
	case "nvx_rvol_freeze":
		r, ok := f.rvols[str("name")]
		if !ok {
			return enoent()
		}
		r.Frozen = true
		return true, nil
	case "nvx_rvol_thaw":
		r, ok := f.rvols[str("name")]
		if !ok {
			return enoent()
		}
		r.Frozen = false
		return true, nil
	case "nvx_rvol_add_member", "nvx_rvol_remove_member", "nvx_rvol_eject_member", "nvx_rvol_retire_member":
		return true, nil
	default:
		return nil, &fakeRPCErr{-38, fmt.Sprintf("unsupported method %s", method)}
	}
}

// fakeLat is a latency histogram with n I/Os in the 100-250 us bucket and slow in the
// above-5 s bucket.
func fakeLat(n, slow uint64) map[string]any {
	counts := make([]uint64, 16)
	counts[2], counts[15] = n, slow
	return map[string]any{"counts": counts, "sum_us": n*200 + slow*6000000, "count": n + slow,
		"bytes": (n + slow) * 4096, "errors": 1}
}

func fakePGInfo(pgs [][]uint32) []any {
	out := []any{}
	for _, ids := range pgs {
		ms := []any{}
		for _, id := range ids {
			ms = append(ms, map[string]any{"id": id, "state": "in_sync"})
		}
		out = append(out, ms)
	}
	return out
}

func (f *fakeDP) wasDeletedWithKey(name string) bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.deletedWithKey[name]
}

func (f *fakeDP) callCount(method string) int {
	f.mu.Lock()
	defer f.mu.Unlock()
	n := 0
	for _, c := range f.calls {
		if c == method {
			n++
		}
	}
	return n
}

func (f *fakeDP) volume(name string) (fakeVol, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	v, ok := f.vols[name]
	if !ok {
		return fakeVol{}, false
	}
	return *v, true
}

func (f *fakeDP) subsystem(nqn string) (fakeSub, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	s, ok := f.subs[nqn]
	if !ok {
		return fakeSub{}, false
	}
	out := *s
	out.Hosts, out.PSK = slices.Clone(s.Hosts), map[string]string{}
	for h, k := range s.PSK {
		out.PSK[h] = k
	}
	return out, true
}

func (f *fakeDP) rvol(name string) (fakeRvol, bool) {
	f.mu.Lock()
	defer f.mu.Unlock()
	r, ok := f.rvols[name]
	if !ok {
		return fakeRvol{}, false
	}
	return *r, true
}

// rvolPGMembers lists every member slot of every PG of a running rvol.
func (f *fakeDP) rvolPGMembers(name string) []uint32 {
	f.mu.Lock()
	defer f.mu.Unlock()
	var out []uint32
	if r, ok := f.rvols[name]; ok {
		for _, ids := range r.PGs {
			out = append(out, ids...)
		}
	}
	return out
}

// restartNBD forgets every NBD device, as a data plane restart does; the kernel refuses
// them from then on, although the data plane picks the first one again.
func (f *fakeDP) restartNBD() {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.nbdRefused = map[string]bool{}
	for dev := range f.nbds {
		f.nbdRefused[dev] = true
	}
	f.nbds, f.nbdNext = nil, 0
}

// note appends an event of another fake (the host) to the call log, for ordering checks.
func (f *fakeDP) note(ev string) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.calls = append(f.calls, ev)
}

func (f *fakeDP) callLog() []string {
	f.mu.Lock()
	defer f.mu.Unlock()
	return append([]string(nil), f.calls...)
}
