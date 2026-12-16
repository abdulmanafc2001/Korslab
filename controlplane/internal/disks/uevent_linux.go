package disks

import (
	"context"
	"strings"
	"syscall"
)

// WatchBlock calls kick on every kernel uevent of the block subsystem (a disk added,
// removed or changed). It needs no udev: it listens on the kernel's uevent netlink
// group directly. It returns when ctx ends or the socket fails; callers rescan
// periodically as well, so a lost event is only a delay.
func WatchBlock(ctx context.Context, kick func(action, dev string)) error {
	fd, err := syscall.Socket(syscall.AF_NETLINK, syscall.SOCK_DGRAM|syscall.SOCK_CLOEXEC, syscall.NETLINK_KOBJECT_UEVENT)
	if err != nil {
		return err
	}
	defer syscall.Close(fd)
	if err := syscall.Bind(fd, &syscall.SockaddrNetlink{Family: syscall.AF_NETLINK, Groups: 1}); err != nil {
		return err
	}
	// A 1 s receive timeout lets the loop notice ctx.
	tv := syscall.Timeval{Sec: 1}
	if err := syscall.SetsockoptTimeval(fd, syscall.SOL_SOCKET, syscall.SO_RCVTIMEO, &tv); err != nil {
		return err
	}
	buf := make([]byte, 64<<10)
	for ctx.Err() == nil {
		n, _, err := syscall.Recvfrom(fd, buf, 0)
		if err == syscall.EAGAIN || err == syscall.EINTR {
			continue
		}
		if err != nil {
			return err
		}
		if action, dev, ok := parseUevent(buf[:n]); ok {
			kick(action, dev)
		}
	}
	return ctx.Err()
}

// parseUevent reads "action@devpath\0KEY=VALUE\0..." and keeps block-subsystem disks.
func parseUevent(b []byte) (action, dev string, ok bool) {
	var subsys, devtype string
	for i, f := range strings.Split(string(b), "\x00") {
		switch {
		case i == 0:
			action, _, _ = strings.Cut(f, "@")
		case strings.HasPrefix(f, "SUBSYSTEM="):
			subsys = f[len("SUBSYSTEM="):]
		case strings.HasPrefix(f, "DEVTYPE="):
			devtype = f[len("DEVTYPE="):]
		case strings.HasPrefix(f, "DEVNAME="):
			dev = f[len("DEVNAME="):]
		}
	}
	return action, dev, subsys == "block" && (devtype == "disk" || devtype == "partition")
}
