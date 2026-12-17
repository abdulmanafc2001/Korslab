// Package disks finds a node's block devices and decides which ones Korslab may claim
// (Phase 2 M4.5, spec 3.2 and 11). The rule is the one of Ceph's ceph-volume and Rook:
// only a completely empty disk is eligible. A disk with partitions, a filesystem, LVM,
// RAID or Ceph signature, a mount, a holder (device-mapper, md) or any non-zero byte in
// its first or last MiB is reported with the reason and never written.
//
// The inventory scan only reads: sysfs first, and the device's first and last MiB only
// when sysfs found nothing in the way. It never opens a device exclusively, so it cannot
// make another program's exclusive open (ceph-osd, mkfs) fail. Claiming a disk (M4.5b)
// opens it with O_EXCL and probes again before writing.
package disks

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

// ProbeSpan is how much of each end of a disk is read: every partition table, volume
// manager, RAID and filesystem label Korslab knows of lies within it (the backup GPT,
// md 0.90/1.0 and ZFS labels at the end; the rest at the start).
const ProbeSpan = 1 << 20

const nvxBlock = 4096

// KorslabMagic is NVX_SB_MAGIC ("SDSPOOL1" little-endian) at offset 0 of the superblock,
// which is in the first and the last 4 KiB block of every pool disk.
const KorslabMagic = 0x314C4F4F50534453

// Content is what a probe found.
type Content struct {
	Empty    bool   // every probed byte is zero
	Korslab    bool   // a Korslab superblock: PoolUUID, DiskID, Tier are set
	PoolUUID string // 8-4-4-4-12
	DiskID   uint16
	Tier     uint8
	What     string // why the disk is not empty (signature name, or where data was seen)
}

type sig struct {
	off  int64 // from the start; negative: from the end
	data []byte
	name string
}

var sigs = []sig{
	{0, []byte("LUKS\xba\xbe"), "LUKS encryption header"},
	{0, []byte("XFSB"), "XFS filesystem"},
	{0, []byte("bluestore block device"), "Ceph BlueStore OSD"},
	{1080, []byte{0x53, 0xef}, "ext2/3/4 filesystem"},
	{65600, []byte("_BHRfS_M"), "Btrfs filesystem"},
	{512, []byte("LABELONE"), "LVM physical volume"},
	{0, []byte("LABELONE"), "LVM physical volume"},
	{4096 - 10, []byte("SWAPSPACE2"), "swap space"},
	{4096 - 10, []byte("SWAP-SPACE"), "swap space"},
	{3, []byte("NTFS    "), "NTFS filesystem"},
	{82, []byte("FAT32   "), "FAT32 filesystem"},
	{54, []byte("FAT1"), "FAT filesystem"},
	{32769, []byte("CD001"), "ISO 9660 image"},
	{512, []byte("EFI PART"), "GPT partition table"},
	{4096, []byte("EFI PART"), "GPT partition table"},
	{-512, []byte("EFI PART"), "GPT partition table (backup)"},
	{-4096, []byte("EFI PART"), "GPT partition table (backup)"},
	{4096, []byte{0xfc, 0x4e, 0x2b, 0xa9}, "Linux md RAID member (1.2)"},
	{0, []byte{0xfc, 0x4e, 0x2b, 0xa9}, "Linux md RAID member (1.1)"},
	{510, []byte{0x55, 0xaa}, "MBR partition table or boot sector"},
}

// Probe reads the first and last ProbeSpan bytes of a device of size bytes.
func Probe(r io.ReaderAt, size int64) (Content, error) {
	if size <= 0 {
		return Content{}, errors.New("size unknown")
	}
	n := min(size, ProbeSpan)
	head := make([]byte, n)
	if _, err := r.ReadAt(head, 0); err != nil {
		return Content{}, fmt.Errorf("read the first %d bytes: %w", n, err)
	}
	tail := make([]byte, n)
	if _, err := r.ReadAt(tail, size-n); err != nil {
		return Content{}, fmt.Errorf("read the last %d bytes: %w", n, err)
	}
	return probeBuf(head, tail, size), nil
}

func probeBuf(head, tail []byte, size int64) Content {
	for _, b := range [][]byte{head, tail[len(tail)-min(len(tail), nvxBlock):]} {
		if len(b) >= 64 && binary.LittleEndian.Uint64(b) == KorslabMagic {
			u := b[16:32]
			return Content{Korslab: true, DiskID: binary.LittleEndian.Uint16(b[48:]), Tier: b[50],
				PoolUUID: fmt.Sprintf("%x-%x-%x-%x-%x", u[0:4], u[4:6], u[6:8], u[8:10], u[10:16]),
				What:     "Korslab pool disk"}
		}
	}
	for _, s := range sigs {
		b, off := head, s.off
		if off < 0 {
			b, off = tail, int64(len(tail))+off
		}
		if off >= 0 && off+int64(len(s.data)) <= int64(len(b)) && bytes.Equal(b[off:off+int64(len(s.data))], s.data) {
			return Content{What: s.name}
		}
	}
	// md 0.90 and 1.0 keep their superblock 64 KiB-aligned near the end.
	if size >= 128<<10 {
		md := (size &^ (64<<10 - 1)) - 64<<10
		if o := md - (size - int64(len(tail))); o >= 0 && o+4 <= int64(len(tail)) &&
			bytes.Equal(tail[o:o+4], []byte{0xfc, 0x4e, 0x2b, 0xa9}) {
			return Content{What: "Linux md RAID member (0.90/1.0)"}
		}
	}
	if i := firstNonZero(head); i >= 0 {
		return Content{What: fmt.Sprintf("unrecognized data at byte %d", i)}
	}
	if i := firstNonZero(tail); i >= 0 {
		return Content{What: fmt.Sprintf("unrecognized data at byte %d", size-int64(len(tail))+int64(i))}
	}
	return Content{Empty: true}
}

func firstNonZero(b []byte) int {
	for i := 0; i < len(b); i += 8 {
		if i+8 <= len(b) {
			if binary.LittleEndian.Uint64(b[i:]) == 0 {
				continue
			}
		}
		for j := i; j < min(i+8, len(b)); j++ {
			if b[j] != 0 {
				return j
			}
		}
	}
	return -1
}
