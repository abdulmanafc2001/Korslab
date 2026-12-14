package placement

import "testing"

func BenchmarkPlace100Nodes(b *testing.B) {
	m, _ := NewMap(cluster(10, 10, []float64{1, 2, 4}))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		_, _ = m.Place(PGKey([]byte("v"), uint32(i)), 3)
	}
}

func BenchmarkSegmentToPG(b *testing.B) {
	v := []byte("0b5c3a5e-6a3e-4d43-9a43-0c1f6f1c7a11")
	for i := 0; i < b.N; i++ {
		_ = SegmentToPG(v, uint64(i), 256)
	}
}
