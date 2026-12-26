// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"encoding/binary"
	"path"
	"sync"
	"syscall"

	"golang.org/x/sys/unix"
)

// Watches are acquired only while the filtered view lists an allowed
// directory. An event is an invalidation hint, never a stream of host names.
// A bounded watch set and nonblocking datagrams keep Finder independent from
// indexer progress. Reconciliation remains necessary for missed events.
type notifier struct {
	input, output int
	to            *unix.SockaddrUnix
	mu            sync.Mutex
	watched       map[int]string
	stop, done    chan struct{}
}

const maxWatches = 16384
const watchMask = unix.IN_ONLYDIR | unix.IN_CREATE | unix.IN_DELETE | unix.IN_CLOSE_WRITE | unix.IN_MOVED_TO | unix.IN_MOVED_FROM | unix.IN_ATTRIB | unix.IN_DELETE_SELF | unix.IN_MOVE_SELF

func newNotifier(socket string) (*notifier, error) {
	if !validPath(socket) || len(socket) >= 108 {
		return nil, syscall.EINVAL
	}
	if err := privateDir(path.Dir(socket), false); err != nil {
		return nil, err
	}
	input, err := unix.InotifyInit1(unix.IN_CLOEXEC | unix.IN_NONBLOCK)
	if err != nil {
		return nil, err
	}
	output, err := unix.Socket(unix.AF_UNIX, unix.SOCK_DGRAM|unix.SOCK_NONBLOCK|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		unix.Close(input)
		return nil, err
	}
	e := &notifier{input: input, output: output, to: &unix.SockaddrUnix{Name: socket}, watched: map[int]string{}, stop: make(chan struct{}), done: make(chan struct{})}
	go e.listen()
	return e, nil
}
func (e *notifier) watch(p string, dir *pinned) {
	e.mu.Lock()
	defer e.mu.Unlock()
	if len(e.watched) >= maxWatches {
		return
	}
	wd, err := unix.InotifyAddWatch(e.input, dir.proc(), watchMask)
	if err == nil {
		e.watched[wd] = p
	}
}
func (e *notifier) emit(p string) {
	_ = unix.Sendto(e.output, []byte(p), unix.MSG_DONTWAIT|unix.MSG_NOSIGNAL, e.to)
}
func (e *notifier) listen() {
	defer close(e.done)
	buf := make([]byte, 65536)
	poll := []unix.PollFd{{Fd: int32(e.input), Events: unix.POLLIN}}
	for {
		select {
		case <-e.stop:
			return
		default:
		}
		n, err := unix.Poll(poll, 150)
		if err == syscall.EINTR || n == 0 {
			continue
		}
		if err != nil {
			return
		}
		n, err = unix.Read(e.input, buf)
		if err == syscall.EAGAIN || err == syscall.EINTR {
			continue
		}
		if err != nil || n <= 0 {
			return
		}
		dirs := map[string]bool{}
		for i := 0; i+unix.SizeofInotifyEvent <= n; {
			wd := int(int32(binary.NativeEndian.Uint32(buf[i:])))
			mask := binary.NativeEndian.Uint32(buf[i+4:])
			i += unix.SizeofInotifyEvent + int(binary.NativeEndian.Uint32(buf[i+12:]))
			if mask&unix.IN_Q_OVERFLOW != 0 {
				dirs["/"] = true
				continue
			}
			e.mu.Lock()
			p, ok := e.watched[wd]
			if mask&(unix.IN_IGNORED|unix.IN_MOVE_SELF|unix.IN_DELETE_SELF) != 0 {
				delete(e.watched, wd)
				if mask&unix.IN_MOVE_SELF != 0 {
					_, _ = unix.InotifyRmWatch(e.input, uint32(wd))
				}
			}
			e.mu.Unlock()
			if ok {
				dirs[p] = true
			}
		}
		for dir := range dirs {
			e.emit(dir)
		}
	}
}
func (e *notifier) close() {
	close(e.stop)
	<-e.done
	unix.Close(e.input)
	unix.Close(e.output)
}
