package metrics

import (
	"bytes"
	"strings"
	"testing"
)

func TestWriteParseRoundTrip(t *testing.T) {
	s := NewSet()
	s.Gauge("korslab_up", "Up.", 1, "node", "a")
	s.Counter("korslab_reads_total", "Reads.", 42, "volume", `we"ird\name`+"\n")
	s.Gauge("korslab_up", "Up.", 0, "node", "b")
	s.Histogram("korslab_lat_seconds", "Latency.", []float64{0.001, 0.01}, []uint64{3, 2, 1}, 0.05, "volume", "v1")
	if err := s.Err(); err != nil {
		t.Fatal(err)
	}
	var b bytes.Buffer
	if _, err := s.WriteTo(&b); err != nil {
		t.Fatal(err)
	}
	out := b.String()
	if strings.Count(out, "# TYPE korslab_up gauge") != 1 {
		t.Fatalf("one TYPE per family:\n%s", out)
	}
	sc, err := Parse(&b)
	if err != nil {
		t.Fatalf("parse: %v\n%s", err, out)
	}
	if v, ok := sc.Get("korslab_up", "node", "b"); !ok || v != 0 {
		t.Fatalf("korslab_up{node=b} = %v %v", v, ok)
	}
	if v, ok := sc.Get("korslab_reads_total", "volume", `we"ird\name`+"\n"); !ok || v != 42 {
		t.Fatalf("escaped label lost: %v %v\n%s", v, ok, out)
	}
	for le, want := range map[string]float64{"0.001": 3, "0.01": 5, "+Inf": 6} {
		if v, _ := sc.Get("korslab_lat_seconds_bucket", "volume", "v1", "le", le); v != want {
			t.Fatalf("bucket le=%s = %v, want %v (cumulative)", le, v, want)
		}
	}
	if v, _ := sc.Get("korslab_lat_seconds_count", "volume", "v1"); v != 6 {
		t.Fatalf("count = %v", v)
	}
	if sum, n := sc.Sum("korslab_up"); n != 2 || sum != 1 {
		t.Fatalf("Sum = %v over %d", sum, n)
	}
}

func TestSetRejectsMisuse(t *testing.T) {
	for name, f := range map[string]func(s *Set){
		"counter name":  func(s *Set) { s.Counter("korslab_reads", "x", 1) },
		"bad name":      func(s *Set) { s.Gauge("1bad", "x", 1) },
		"type clash":    func(s *Set) { s.Gauge("a_total", "x", 1); s.Counter("a_total", "x", 1) },
		"duplicate":     func(s *Set) { s.Gauge("a", "x", 1, "n", "1"); s.Gauge("a", "x", 2, "n", "1") },
		"odd labels":    func(s *Set) { s.Gauge("a", "x", 1, "n") },
		"reserved":      func(s *Set) { s.Gauge("a", "x", 1, "__n", "1") },
		"bucket counts": func(s *Set) { s.Histogram("h", "x", []float64{1}, []uint64{1}, 0) },
		"bounds order":  func(s *Set) { s.Histogram("h", "x", []float64{2, 1}, []uint64{1, 1, 1}, 0) },
	} {
		s := NewSet()
		f(s)
		if s.Err() == nil {
			t.Errorf("%s: no error", name)
		}
	}
}

func TestParseRejectsBadExpositions(t *testing.T) {
	for name, text := range map[string]string{
		"no type":        "a 1\n",
		"split family":   "# TYPE a gauge\na 1\n# TYPE b gauge\nb 1\na{x=\"1\"} 2\n",
		"duplicate":      "# TYPE a gauge\na 1\na 2\n",
		"negative ctr":   "# TYPE a_total counter\na_total -1\n",
		"ctr name":       "# TYPE a counter\na 1\n",
		"not cumulative": "# TYPE h histogram\nh_bucket{le=\"1\"} 5\nh_bucket{le=\"+Inf\"} 4\nh_sum 1\nh_count 4\n",
		"count mismatch": "# TYPE h histogram\nh_bucket{le=\"+Inf\"} 4\nh_sum 1\nh_count 5\n",
		"no inf bucket":  "# TYPE h histogram\nh_bucket{le=\"1\"} 4\nh_sum 1\nh_count 4\n",
		"bad label":      "# TYPE a gauge\na{x=1} 1\n",
		"bad value":      "# TYPE a gauge\na one\n",
	} {
		if _, err := Parse(strings.NewReader(text)); err == nil {
			t.Errorf("%s: parsed", name)
		}
	}
}
