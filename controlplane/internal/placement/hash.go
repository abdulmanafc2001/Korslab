// Package placement implements the v4.3 spec Section 5.2 placement pipeline:
//
//	segment -> PG     : Jump Consistent Hash (Lamping & Veach)
//	PG      -> nodes  : weighted Rendezvous / HRW with a failure-domain (rack) rule
//
// Every function here is deterministic and must match the C data plane bit for bit:
// the Nexus routes I/O with the same hashes. Do not change them without a format
// version bump.
package placement

import "math"

// FNV1a64 hashes bytes with 64-bit FNV-1a.
func FNV1a64(b []byte) uint64 {
	h := uint64(0xcbf29ce484222325)
	for _, c := range b {
		h ^= uint64(c)
		h *= 0x100000001b3
	}
	return h
}

// Mix64 is the splitmix64 finaliser: a cheap, well-distributed 64-bit mixer.
func Mix64(z uint64) uint64 {
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
	z = (z ^ (z >> 27)) * 0x94d049bb133111eb
	return z ^ (z >> 31)
}

// SegmentKey is the Jump Hash input for one segment of a volume.
func SegmentKey(volumeUUID []byte, segment uint64) uint64 {
	return Mix64(FNV1a64(volumeUUID) + segment*0x9e3779b97f4a7c15)
}

// JumpHash maps key to a bucket in [0, numBuckets). When numBuckets grows from n to
// n+1, a key either keeps its bucket or moves to bucket n (minimal movement).
func JumpHash(key uint64, numBuckets int32) int32 {
	if numBuckets <= 0 {
		return -1
	}
	var b, j int64 = -1, 0
	for j < int64(numBuckets) {
		b = j
		key = key*2862933555777941757 + 1
		j = int64(float64(b+1) * (float64(int64(1)<<31) / float64((key>>33)+1)))
	}
	return int32(b)
}

// unit maps a 64-bit hash to the open interval (0, 1).
func unit(h uint64) float64 {
	return (float64(h>>11) + 0.5) / (1 << 53)
}

// Score is the weighted HRW score of a node for a PG: -w / ln(u), u in (0,1).
// Higher wins. Same maths as Ceph straw2: each node wins with probability w / sum(w).
func Score(pgKey, nodeKey uint64, weight float64) float64 {
	if weight <= 0 {
		return math.Inf(-1)
	}
	u := unit(Mix64(pgKey ^ Mix64(nodeKey)))
	return -weight / math.Log(u)
}
