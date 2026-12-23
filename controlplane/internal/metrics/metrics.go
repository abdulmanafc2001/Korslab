// Package metrics writes the Prometheus text exposition format (version 0.0.4) without
// a client library: the agent builds a Set on every scrape from the data plane's counters
// and etcd, so there is no long-lived registry to keep in step with them.
//
// It also has a strict parser (Parse) that the tests use to check what the agent serves.
package metrics

import (
	"bufio"
	"fmt"
	"io"
	"math"
	"regexp"
	"sort"
	"strconv"
	"strings"
)

// ContentType is the media type of the text format.
const ContentType = "text/plain; version=0.0.4; charset=utf-8"

// Metric types.
const (
	Gauge     = "gauge"
	Counter   = "counter"
	Histogram = "histogram"
)

var nameRE = regexp.MustCompile(`^[a-zA-Z_:][a-zA-Z0-9_:]*$`)
var labelRE = regexp.MustCompile(`^[a-zA-Z_][a-zA-Z0-9_]*$`)

type sample struct {
	suffix string // "", "_bucket", "_sum", "_count"
	labels string // rendered {...} or ""
	value  float64
}

type family struct {
	name, typ, help string
	samples         []sample
	seen            map[string]bool // suffix+labels: one sample per series
}

// Set is the samples of one scrape, grouped by metric family in first-use order.
type Set struct {
	fams   []*family
	byName map[string]*family
	err    error
}

// NewSet returns an empty Set.
func NewSet() *Set { return &Set{byName: map[string]*family{}} }

// Err reports the first misuse (bad name, type clash, duplicate series), if any. WriteTo
// still writes the valid samples.
func (s *Set) Err() error { return s.err }

func (s *Set) fail(format string, a ...any) {
	if s.err == nil {
		s.err = fmt.Errorf(format, a...)
	}
}

func (s *Set) family(name, typ, help string) *family {
	if f, ok := s.byName[name]; ok {
		if f.typ != typ {
			s.fail("metric %s: type %s, already %s", name, typ, f.typ)
			return nil
		}
		return f
	}
	if !nameRE.MatchString(name) {
		s.fail("bad metric name %q", name)
		return nil
	}
	if typ == Counter && !strings.HasSuffix(name, "_total") {
		s.fail("counter %s must end in _total", name)
		return nil
	}
	f := &family{name: name, typ: typ, help: help, seen: map[string]bool{}}
	s.fams = append(s.fams, f)
	s.byName[name] = f
	return f
}

// renderLabels renders name/value pairs; extra pairs (le) come last.
func (s *Set) renderLabels(kv []string, extra ...string) (string, bool) {
	if len(kv)%2 != 0 {
		s.fail("odd label list %q", kv)
		return "", false
	}
	all := append(append([]string{}, kv...), extra...)
	if len(all) == 0 {
		return "", true
	}
	var b strings.Builder
	b.WriteByte('{')
	names := map[string]bool{}
	for i := 0; i < len(all); i += 2 {
		if !labelRE.MatchString(all[i]) || strings.HasPrefix(all[i], "__") || names[all[i]] {
			s.fail("bad or repeated label name %q", all[i])
			return "", false
		}
		names[all[i]] = true
		if i > 0 {
			b.WriteByte(',')
		}
		b.WriteString(all[i])
		b.WriteString(`="`)
		b.WriteString(escapeLabel(all[i+1]))
		b.WriteByte('"')
	}
	b.WriteByte('}')
	return b.String(), true
}

func escapeLabel(v string) string {
	if !strings.ContainsAny(v, "\\\"\n") {
		return v
	}
	r := strings.NewReplacer(`\`, `\\`, `"`, `\"`, "\n", `\n`)
	return r.Replace(v)
}

func (s *Set) add(f *family, suffix, labels string, v float64) {
	key := suffix + labels
	if f.seen[key] {
		s.fail("duplicate series %s%s%s", f.name, suffix, labels)
		return
	}
	f.seen[key] = true
	f.samples = append(f.samples, sample{suffix: suffix, labels: labels, value: v})
}

func (s *Set) simple(typ, name, help string, v float64, kv []string) {
	f := s.family(name, typ, help)
	if f == nil {
		return
	}
	if l, ok := s.renderLabels(kv); ok {
		s.add(f, "", l, v)
	}
}

// Gauge adds one gauge sample; kv are label name/value pairs.
func (s *Set) Gauge(name, help string, v float64, kv ...string) { s.simple(Gauge, name, help, v, kv) }

// Counter adds one counter sample (name ends in _total).
func (s *Set) Counter(name, help string, v float64, kv ...string) {
	s.simple(Counter, name, help, v, kv)
}

// Histogram adds one histogram series. bounds are the upper bounds in increasing order;
// counts has len(bounds)+1 entries, NOT cumulative, the last one above the largest bound.
func (s *Set) Histogram(name, help string, bounds []float64, counts []uint64, sum float64, kv ...string) {
	f := s.family(name, Histogram, help)
	if f == nil {
		return
	}
	if len(counts) != len(bounds)+1 {
		s.fail("histogram %s: %d counts for %d bounds", name, len(counts), len(bounds))
		return
	}
	for i := 1; i < len(bounds); i++ {
		if !(bounds[i] > bounds[i-1]) {
			s.fail("histogram %s: bounds not increasing", name)
			return
		}
	}
	var cum uint64
	for i, b := range bounds {
		cum += counts[i]
		l, ok := s.renderLabels(kv, "le", formatFloat(b))
		if !ok {
			return
		}
		s.add(f, "_bucket", l, float64(cum))
	}
	cum += counts[len(bounds)]
	l, ok := s.renderLabels(kv, "le", "+Inf")
	if !ok {
		return
	}
	s.add(f, "_bucket", l, float64(cum))
	base, _ := s.renderLabels(kv)
	s.add(f, "_sum", base, sum)
	s.add(f, "_count", base, float64(cum))
}

func formatFloat(v float64) string {
	switch {
	case math.IsInf(v, 1):
		return "+Inf"
	case math.IsInf(v, -1):
		return "-Inf"
	case math.IsNaN(v):
		return "NaN"
	}
	return strconv.FormatFloat(v, 'g', -1, 64)
}

func escapeHelp(h string) string {
	return strings.NewReplacer(`\`, `\\`, "\n", `\n`).Replace(h)
}

// WriteTo writes the text format.
func (s *Set) WriteTo(w io.Writer) (int64, error) {
	bw := bufio.NewWriter(w)
	var n int64
	for _, f := range s.fams {
		if len(f.samples) == 0 {
			continue
		}
		k, _ := fmt.Fprintf(bw, "# HELP %s %s\n# TYPE %s %s\n", f.name, escapeHelp(f.help), f.name, f.typ)
		n += int64(k)
		for _, sm := range f.samples {
			k, _ = fmt.Fprintf(bw, "%s%s%s %s\n", f.name, sm.suffix, sm.labels, formatFloat(sm.value))
			n += int64(k)
		}
	}
	return n, bw.Flush()
}

// ------------------------------------------------------------------- parser (tests)

// Series is one parsed sample.
type Series struct {
	Name   string            // full sample name (with _bucket/_sum/_count)
	Labels map[string]string // label pairs
	Value  float64
}

// Key is Name{a="x",b="y"} with labels sorted: a stable map key.
func (s Series) Key() string { return SeriesKey(s.Name, s.Labels) }

// SeriesKey builds a Key from a name and labels.
func SeriesKey(name string, labels map[string]string) string {
	if len(labels) == 0 {
		return name
	}
	ks := make([]string, 0, len(labels))
	for k := range labels {
		ks = append(ks, k)
	}
	sort.Strings(ks)
	var b strings.Builder
	b.WriteString(name)
	b.WriteByte('{')
	for i, k := range ks {
		if i > 0 {
			b.WriteByte(',')
		}
		fmt.Fprintf(&b, "%s=%q", k, labels[k])
	}
	b.WriteByte('}')
	return b.String()
}

// Scrape is a parsed exposition.
type Scrape struct {
	Types  map[string]string // family name -> type
	Series []Series
	byKey  map[string]float64
}

// Get returns the value of one series and whether it exists. kv are label pairs.
func (sc *Scrape) Get(name string, kv ...string) (float64, bool) {
	m := map[string]string{}
	for i := 0; i+1 < len(kv); i += 2 {
		m[kv[i]] = kv[i+1]
	}
	v, ok := sc.byKey[SeriesKey(name, m)]
	return v, ok
}

// Sum adds every series of name whose labels include kv.
func (sc *Scrape) Sum(name string, kv ...string) (float64, int) {
	var sum float64
	var n int
	for _, s := range sc.Series {
		if s.Name != name {
			continue
		}
		match := true
		for i := 0; i+1 < len(kv); i += 2 {
			if s.Labels[kv[i]] != kv[i+1] {
				match = false
				break
			}
		}
		if match {
			sum += s.Value
			n++
		}
	}
	return sum, n
}

var sampleRE = regexp.MustCompile(`^([a-zA-Z_:][a-zA-Z0-9_:]*)(\{.*\})? (\S+)$`)

// Parse reads the text format strictly: HELP and TYPE before a family's samples, each
// family's samples together, no duplicate series, counters named _total and not negative,
// histogram buckets cumulative with a +Inf bucket equal to _count.
func Parse(r io.Reader) (*Scrape, error) {
	sc := &Scrape{Types: map[string]string{}, byKey: map[string]float64{}}
	done := map[string]bool{} // families already closed
	cur := ""
	sc2 := bufio.NewScanner(r)
	sc2.Buffer(make([]byte, 1<<20), 1<<24)
	line := 0
	for sc2.Scan() {
		line++
		t := sc2.Text()
		if t == "" {
			continue
		}
		if strings.HasPrefix(t, "#") {
			f := strings.SplitN(t, " ", 4)
			if len(f) < 3 || (f[1] != "HELP" && f[1] != "TYPE") {
				continue
			}
			name := f[2]
			if !nameRE.MatchString(name) {
				return nil, fmt.Errorf("line %d: bad name %q", line, name)
			}
			if name != cur {
				if done[name] {
					return nil, fmt.Errorf("line %d: family %s appears twice", line, name)
				}
				if cur != "" {
					done[cur] = true
				}
				cur = name
			}
			if f[1] == "TYPE" {
				if len(f) != 4 {
					return nil, fmt.Errorf("line %d: TYPE without type", line)
				}
				if _, ok := sc.Types[name]; ok {
					return nil, fmt.Errorf("line %d: second TYPE for %s", line, name)
				}
				switch f[3] {
				case Gauge, Counter, Histogram, "summary", "untyped":
				default:
					return nil, fmt.Errorf("line %d: bad type %q", line, f[3])
				}
				sc.Types[name] = f[3]
			}
			continue
		}
		m := sampleRE.FindStringSubmatch(t)
		if m == nil {
			return nil, fmt.Errorf("line %d: bad sample %q", line, t)
		}
		labels, err := parseLabels(m[2])
		if err != nil {
			return nil, fmt.Errorf("line %d: %w", line, err)
		}
		v, err := parseValue(m[3])
		if err != nil {
			return nil, fmt.Errorf("line %d: %w", line, err)
		}
		fam := m[1]
		for _, suf := range []string{"_bucket", "_sum", "_count"} {
			if b := strings.TrimSuffix(m[1], suf); b != m[1] && sc.Types[b] == Histogram {
				fam = b
			}
		}
		typ, ok := sc.Types[fam]
		if !ok {
			return nil, fmt.Errorf("line %d: sample %s without TYPE", line, m[1])
		}
		if fam != cur {
			return nil, fmt.Errorf("line %d: sample of %s inside family %s", line, fam, cur)
		}
		if typ == Histogram && fam == m[1] {
			return nil, fmt.Errorf("line %d: histogram sample %s without suffix", line, m[1])
		}
		if typ == Counter {
			if !strings.HasSuffix(fam, "_total") {
				return nil, fmt.Errorf("line %d: counter %s not named _total", line, fam)
			}
			if v < 0 || math.IsNaN(v) {
				return nil, fmt.Errorf("line %d: counter %s is %v", line, fam, v)
			}
		}
		s := Series{Name: m[1], Labels: labels, Value: v}
		if _, dup := sc.byKey[s.Key()]; dup {
			return nil, fmt.Errorf("line %d: duplicate series %s", line, s.Key())
		}
		sc.byKey[s.Key()] = v
		sc.Series = append(sc.Series, s)
	}
	if err := sc2.Err(); err != nil {
		return nil, err
	}
	return sc, sc.checkHistograms()
}

func parseValue(s string) (float64, error) {
	switch s {
	case "+Inf":
		return math.Inf(1), nil
	case "-Inf":
		return math.Inf(-1), nil
	case "NaN":
		return math.NaN(), nil
	}
	return strconv.ParseFloat(s, 64)
}

func parseLabels(s string) (map[string]string, error) {
	out := map[string]string{}
	if s == "" {
		return out, nil
	}
	s = s[1 : len(s)-1]
	for len(s) > 0 {
		eq := strings.IndexByte(s, '=')
		if eq <= 0 {
			return nil, fmt.Errorf("bad labels %q", s)
		}
		name := s[:eq]
		if !labelRE.MatchString(name) {
			return nil, fmt.Errorf("bad label name %q", name)
		}
		if _, dup := out[name]; dup {
			return nil, fmt.Errorf("repeated label %q", name)
		}
		s = s[eq+1:]
		if len(s) == 0 || s[0] != '"' {
			return nil, fmt.Errorf("label %s: value not quoted", name)
		}
		var b strings.Builder
		i := 1
		for ; i < len(s) && s[i] != '"'; i++ {
			if s[i] == '\\' && i+1 < len(s) {
				i++
				switch s[i] {
				case 'n':
					b.WriteByte('\n')
				case '\\', '"':
					b.WriteByte(s[i])
				default:
					return nil, fmt.Errorf("label %s: bad escape", name)
				}
				continue
			}
			b.WriteByte(s[i])
		}
		if i >= len(s) {
			return nil, fmt.Errorf("label %s: unterminated value", name)
		}
		out[name] = b.String()
		s = s[i+1:]
		if len(s) > 0 {
			if s[0] != ',' {
				return nil, fmt.Errorf("labels: want ',' got %q", s)
			}
			s = s[1:]
		}
	}
	return out, nil
}

func (sc *Scrape) checkHistograms() error {
	type hs struct {
		buckets map[float64]float64
		count   float64
		hasCnt  bool
	}
	all := map[string]*hs{}
	for _, s := range sc.Series {
		var base, suf string
		for _, x := range []string{"_bucket", "_count"} {
			if b := strings.TrimSuffix(s.Name, x); b != s.Name && sc.Types[b] == Histogram {
				base, suf = b, x
			}
		}
		if base == "" {
			continue
		}
		lb := map[string]string{}
		for k, v := range s.Labels {
			if k != "le" {
				lb[k] = v
			}
		}
		key := SeriesKey(base, lb)
		h := all[key]
		if h == nil {
			h = &hs{buckets: map[float64]float64{}}
			all[key] = h
		}
		if suf == "_count" {
			h.count, h.hasCnt = s.Value, true
			continue
		}
		le, ok := s.Labels["le"]
		if !ok {
			return fmt.Errorf("%s: bucket without le", key)
		}
		b, err := parseValue(le)
		if err != nil {
			return fmt.Errorf("%s: bad le %q", key, le)
		}
		h.buckets[b] = s.Value
	}
	for key, h := range all {
		bs := make([]float64, 0, len(h.buckets))
		for b := range h.buckets {
			bs = append(bs, b)
		}
		sort.Float64s(bs)
		if len(bs) == 0 || !math.IsInf(bs[len(bs)-1], 1) {
			return fmt.Errorf("%s: no +Inf bucket", key)
		}
		for i := 1; i < len(bs); i++ {
			if h.buckets[bs[i]] < h.buckets[bs[i-1]] {
				return fmt.Errorf("%s: buckets not cumulative", key)
			}
		}
		if !h.hasCnt || h.count != h.buckets[bs[len(bs)-1]] {
			return fmt.Errorf("%s: _count %v != +Inf bucket %v", key, h.count, h.buckets[bs[len(bs)-1]])
		}
	}
	return nil
}
