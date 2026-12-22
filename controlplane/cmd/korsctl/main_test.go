package main

import (
	"testing"

	"korslab/controlplane/internal/dataplane"
)

func TestParseSize(t *testing.T) {
	cases := []struct {
		in   string
		want uint64
		ok   bool
	}{
		{"1MiB", 1 << 20, true},
		{"1.5GiB", 3 << 29, true},
		{"1TiB", 1 << 40, true},
		{"2TB", 2e12, true},
		{"512MiB", 512 << 20, true},
		{"bad", 0, false},
		{"0GiB", 0, false},
		{"-1GiB", 0, false},
	}
	for _, tc := range cases {
		got, err := parseSize(tc.in)
		if tc.ok && (err != nil || got != tc.want) {
			t.Errorf("parseSize(%q) = %d, %v; want %d", tc.in, got, err, tc.want)
		}
		if !tc.ok && err == nil {
			t.Errorf("parseSize(%q) = %d, want error", tc.in, got)
		}
	}
}

func TestNormalizeTier(t *testing.T) {
	cases := []struct {
		in   string
		want string
		ok   bool
	}{
		{"nvme", "nvme", true},
		{" SSD ", "ssd", true},
		{"Hdd", "hdd", true},
		{"any", "any", true},
		{"", "any", true},
		{"raid", "", false},
	}
	for _, tc := range cases {
		got, err := normalizeTier(tc.in)
		if tc.ok && (err != nil || got != tc.want) {
			t.Errorf("normalizeTier(%q) = %q, %v; want %q", tc.in, got, err, tc.want)
		}
		if !tc.ok && err == nil {
			t.Errorf("normalizeTier(%q) = %q, want error", tc.in, got)
		}
	}
}

func TestParseRvolCreateEncrypted(t *testing.T) {
	opts, err := parseRvolCreate([]string{"--name", "enc", "--size", "2GiB", "--encrypted", "--replicas", "2"})
	if err != nil {
		t.Fatal(err)
	}
	if !opts.Encrypted || opts.Name != "enc" || opts.SizeBytes != 2<<30 || opts.Replicas != 2 {
		t.Fatalf("parsed opts: %+v", opts)
	}
	plain, err := parseRvolCreate([]string{"--name", "plain", "--size", "1GiB"})
	if err != nil {
		t.Fatal(err)
	}
	if plain.Encrypted {
		t.Fatal("plain create parsed as encrypted")
	}
}

func TestVolumeKindAndOrigin(t *testing.T) {
	snap := dataplane.Volume{Name: "snap", Snapshot: true, OriginID: 3, Origin: "vol1"}
	clone := dataplane.Volume{Name: "clone", OriginID: 3, Origin: "vol1"}
	vol := dataplane.Volume{Name: "vol"}
	thick := dataplane.Volume{Name: "t", Thick: true}
	if got := volumeKind(thick); got != "thick" {
		t.Errorf("thick kind = %q", got)
	}
	if got := volumeKind(snap); got != "snapshot" {
		t.Errorf("snapshot kind = %q", got)
	}
	if got := volumeKind(clone); got != "clone" {
		t.Errorf("clone kind = %q", got)
	}
	if got := volumeKind(vol); got != "volume" {
		t.Errorf("volume kind = %q", got)
	}
	if got := volumeOrigin(snap); got != "vol1" {
		t.Errorf("origin = %q", got)
	}
	if got := volumeOrigin(dataplane.Volume{OriginID: 7}); got != "#7" {
		t.Errorf("unnamed origin = %q", got)
	}
	if got := volumeOrigin(vol); got != "-" {
		t.Errorf("no origin = %q", got)
	}
}
