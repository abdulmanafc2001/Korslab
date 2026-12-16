// Package schema defines the etcd key layout (spec Section 5.3) and stored records.
// All keys live under one prefix so the cluster can share an etcd with other users.
package schema

import (
	"fmt"
	"strings"
	"time"
)

// Prefix is the root of every key this system writes.
const Prefix = "/nuvex/v1"

// Node admin states. "in" nodes receive new placements; "out" nodes are drained.
const (
	AdminIn  = "in"
	AdminOut = "out"
)

// Node is the persistent membership record: /nuvex/v1/nodes/<id>.
// It survives restarts and crashes, so a dead node stays visible as "down".
type Node struct {
	ID         string    `json:"id"`
	Addr       string    `json:"addr"`        // data-plane NVMe-oF address host:port
	Rack       string    `json:"rack"`        // failure domain
	WeightTB   float64   `json:"weight_tb"`   // placement weight (usable capacity)
	Admin      string    `json:"admin"`       // in | out
	Registered time.Time `json:"registered"`
}

// Alive is the liveness record: /nuvex/v1/alive/<id>, bound to an etcd lease (TTL).
// It disappears on its own when the agent stops renewing.
type Alive struct {
	ID      string    `json:"id"`
	Version string    `json:"version"`
	Since   time.Time `json:"since"`
}

func NodesPrefix() string     { return Prefix + "/nodes/" }
func AlivePrefix() string     { return Prefix + "/alive/" }
func NodeKey(id string) string  { return NodesPrefix() + id }
func AliveKey(id string) string { return AlivePrefix() + id }

// Volume and PG keys (spec 5.3); used from Phase 2.
func VolumeKey(uuid string) string      { return Prefix + "/volumes/" + uuid }
func PGKey(uuid string, pg uint32) string { return fmt.Sprintf("%s/volumes/%s/pgs/%d", Prefix, uuid, pg) }
func LeaseKey(uuid string) string        { return Prefix + "/volumes/" + uuid + "/lease" }

// IDFromKey returns the last path element of a key.
func IDFromKey(key string) string {
	return key[strings.LastIndexByte(key, '/')+1:]
}

// ValidID accepts ids usable as a single key path element.
func ValidID(id string) error {
	if id == "" || len(id) > 64 {
		return fmt.Errorf("node id must be 1-64 characters")
	}
	for _, c := range id {
		if !(c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || c >= '0' && c <= '9' || c == '-' || c == '_' || c == '.') {
			return fmt.Errorf("node id %q: only letters, digits, '-', '_' and '.' are allowed", id)
		}
	}
	return nil
}
