package main

import (
	"testing"

	"korslab/controlplane/internal/schema"
)

func TestRebuildFormatting(t *testing.T) {
	r := schema.Rebuild{TotalBytes: 1000 << 20, LeftBytes: 250 << 20, BytesPerSec: 50 << 20}
	if got := percentDone(r); got != "75%" {
		t.Fatalf("percent %q", got)
	}
	if got := timeLeft(r); got != "5s" {
		t.Fatalf("time left %q", got)
	}
	if got := formatRate(500e6); got != "500.0 MB/s" {
		t.Fatalf("rate %q", got)
	}
	if percentDone(schema.Rebuild{}) != "-" || timeLeft(schema.Rebuild{LeftBytes: 1}) != "-" {
		t.Fatal("unknown totals or rates must show -")
	}
}
